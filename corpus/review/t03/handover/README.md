# Round r12 on ../TODO.md (T1-T37): state when the run was stopped (29 Dec)

## Validated, on `cxx23` (77ffaa26e)
Readability: 0 regressions on npm, 1 accepted loss on review, expectations met.
Unit programs (172) and python tests pass (r5_big_paths only fails under load).
Over the 490 review texts of tranche 3 (4b0503fe1 -> this tree less one printer
change): lines 2,093,393 -> 1,641,743; `mem[` 711,771 -> 430,872; raw reverts
5,866 -> 4,024. T1-T37 are NOT all done.

## Not validated: do not merge into `cxx23` before a clean whole check
- `wip/t03/integration`: `cxx23` + packages 1, 2, 3, 4, 8. Builds. The whole
  readability check was stopped early. In the unit run, also stopped early,
  `fixtures`, `r12_buffers_joins_loops`, `r12_calldata_copies` and
  `r12_constant_words` returned 1 (not investigated).
- `wip/t03/lotN` (N = 1..9): each package's own branch. Lots 2, 3, 6, 7, 8 and 9
  end with a "WIP" commit that was neither built nor tested.

Lots: 1 dead writes; 2 words at constant places; 3 buffers, structs, arrays;
4 pointer bounds, copies; 5 returned data, memory objects; 6 loops;
7 text structure; 8 storage and names; 9 expressions, events, SafeMath.

## Known open points
- c00561: unknownfb4c5519 / unknownd0aa46b1 shrank from 22k lines to 188 with
  lot 4's T6: verify by execution before trusting it.
- Lot 3 makes decompiling much slower (12 contracts: 41 s -> 90 s).
- to_*.md: regressions and items left for each lot; reports_*.md: what each did.
