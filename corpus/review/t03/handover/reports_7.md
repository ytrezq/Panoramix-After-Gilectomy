# Package 7: the structure of the text (worktree 67, branch r12-67)

T16 (arms never joined again), T34 (the aborts after them), T17 (one call or log of two paths), T18 (dead arms), T33
(jumps to a computed address). State on 29 December, 01:00: T16, T17, T18, T33 committed and merged with `u1-refactor`
(7e1e1b843), their last check in the run lane; T34 written, not handed in (see its section).

Nothing here knows a compiler, a library or a contract; each rule's proof is in the source file named and in DESIGN.md
("The arms of a test joined", "Two explorations, one text", "What a write left, known at its next read", "One call, one
log of two paths", "Where a recursive function starts", "One variable for the two a copy joins").

## T16 - arms never joined again: fixed (407d84f40, 886951c2d)

- **Cause.** The VM merged the arms of a test only when they got to a block in step; a longer arm left what follows
  explored, and printed, once for each arm, then once for each arm of the next test in each copy.
- **Fix.** `vm/vm_rounds.cpp`, `vm/flow.*`: a path waits at a join while another may still get there. A function whose
  plain exploration copied enough lines is explored once more with its arms joined, made to its text twice, and the
  joined text is printed only where none of the counts of tools/readability.py has grown and no name is lost
  (`output/text_forms.*`). Where the plain exploration doesn't finish, round 5's schedule stands in its place.
- **The names the joins make** (`output/one_name.cpp`): the two variables of a copy `_12 = _3` are one where no line
  needs both with two values (the interference of a register allocator): `x = a; if c: x = b`, as in the source, not
  `if c: _12 = b else: _12 = _3`. 134,000 such lines in the texts, an `if` for many.

## T17 - one call, one log of two paths: fixed but for those below

`simplify/shared.cpp`: the call (the log) at the end of each arm, where what it is given is known on each path.

## T18 - dead arms: fixed

`simplify/conds.cpp`, `effects.cpp`: the word a transient or a storage write left is known at its next read (a slot
written through a copy of a read of the state too; a STATICCALL changes neither); `vars.cpp` put_numbers: a variable
every assignment of which sets one number is that number.

## T33 - "jumps through a table": fixed

Not a table: a recursive function met past its start - in a helper it calls first - whose "parameter" was the helper's
return address, so that its return was a jump to a parameter. `vm.cpp` call_entry, merged_start: its start is the block
that has no code address among its arguments; explored again from there.

## T34 - the aborts of c01115
