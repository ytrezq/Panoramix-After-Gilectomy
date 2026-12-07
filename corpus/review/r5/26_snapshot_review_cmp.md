# Readability: logs/cr1_review -> build/readability/review

390 texts compared (0 only in the old set, 0 only in the new).
17 regressions in 9 texts.
0 allow lines no regression needs, 0 whose count can go down.

| rule | regressions | texts | total before | total after |
|---|---|---|---|---|
| raw_revert (reverts printed as raw memory) | 0 | 0 | 5565 | 5520 |
| raw_return (returns printed as raw memory) | 0 | 0 | 713 | 705 |
| raw_args (calls' arguments holding raw memory) | 1 | 1 | 7363 | 6941 |
| raw_fn (calls whose function is a memory slice) | 2 | 1 | 49 | 51 |
| raw_log (events whose data hold raw memory) | 0 | 0 | 1060 | 1046 |
| ptr_diff (differences of free-pointer reads left unfolded) | 1 | 1 | 4736 | 4668 |
| raw_stor (storage keys or hashes of raw memory) | 0 | 0 | 1979 | 1854 |
| split_args (arguments split in byte slices) | 0 | 0 | 27 | 27 |
| copy_loops (memory copies left as loops) | 0 | 0 | 7737 | 7333 |
| while_true (`while True` loops) | 0 | 0 | 328 | 328 |
| labels (loop labels (continue loopN)) | 0 | 0 | 12 | 12 |
| unused_gas (GAS reads nothing uses) | 0 | 0 | 3 | 3 |
| offset_loop (loop variables carried as an offset of a hash) | 0 | 0 | 0 | 0 |
| partial_store (stores of the 28 bytes after a selector) | 0 | 0 | 12 | 12 |
| raw_error (Error(string) reverts printed word by word) | 0 | 0 | 732 | 736 |
| inline_gas (GAS read inside an expression) | 1 | 1 | 41 | 42 |
| time_const (big constants factored by a time unit) | 0 | 0 | 0 | 0 |
| rotated (rotated loops (while _x + 1 != N)) | 0 | 0 | 0 | 0 |
| identity (unused identity-precompile copies) | 0 | 0 | 0 | 0 |
| odd_hex (words printed with 63 hex digits) | 0 | 0 | 0 | 0 |
| long (lines over 240 characters) | 5 | 4 | 20694 | 20750 |
| rounded (lines with four or more rounded lengths) | 1 | 1 | 5547 | 5568 |
| mem_writes (raw memory writes) | 0 | 0 | 389132 | 387821 |
| depth (the deepest nesting) | 0 | 0 | 26811 | 26811 |
| mean_depth (the mean nesting, in hundredths of a level) | 0 | 0 |  |  |
| chars (the function's size in characters) | 0 | 0 | 102999250 | 102892746 |
| structs (`def storage` lines with a struct) | 0 | 0 | 376 | 376 |
| cut (paths cut: abort lines, ifs whose other side falls through to one) | 0 | 0 | 48 | 48 |
| silent (paths cut that fall through to an abort far from their test) | 0 | 0 | 0 | 0 |
| lazy_safemath2 (lines whose first SafeMath call follows an `and` / `or`) | 1 | 1 | 215 | 216 |
| event_piece_name (an event's input named on a piece of its data that isn't a word) | 0 | 0 | 0 | 0 |
| event_listed_names (an event's names in its signature, its values listed after it) | 0 | 0 | 0 | 0 |
| stor_fixed (`def storage`: fixed arrays of no length a slot names (stor<N>)) | 0 | 0 | 4 | 4 |
| hashed_decl (`def storage` mappings named after a hashed slot) | 0 | 0 | 80 | 80 |
| error_in_bytes (reverts of a constant ending with zero bytes, then memory) | 0 | 0 | 0 | 0 |
| sm_same_operands (SafeMath product checks of a * b / a against a) | 0 | 0 | 0 | 0 |
| packed_reads (packed elements read as masks of their slot) | 0 | 0 | 185 | 185 |
| packed_writes (packed elements written as their slot's word) | 0 | 0 | 24 | 24 |
| slot_arith (fields written as whole-slot arithmetic) | 0 | 0 | 55 | 55 |
| addr_slice (address words read as 12 zero bytes and a 20-byte memory slice) | 0 | 0 | 0 | 0 |
| dec_bytes (numbers of fewer than 32 bytes written to memory in decimal) | 0 | 0 | 0 | 0 |
| xor_select2 (branchless selects printed as xor arithmetic) | 0 | 0 | 150 | 150 |
| abs_xor (absolute values of signed words printed as an xor of their sign) | 0 | 0 | 0 | 0 |
| byte_chain (bytes of memory read one by one and or'ed) | 0 | 0 | 0 | 0 |
| slice_check2 (slices at the top of a word as products or shifts) | 0 | 0 | 331 | 331 |
| neg_test (zero tests of a negated sum) | 0 | 0 | 41 | 41 |
| or_selector (selectors OR'ed with the word written after them) | 0 | 0 | 5 | 5 |
| args_cut (call arguments cut where overlapping stores wrote them) | 0 | 0 | 0 | 0 |
| distributed (sums whose neighbouring products share a factor) | 0 | 0 | 0 | 0 |
| text_word (a length, then its text as a hex word) | 0 | 0 | 332 | 332 |
| slot_first_header (`def storage` headers of a language (every mapping slot first)) | 0 | 0 | 0 | 0 |
| lost_strings (revert strings no longer shown) | 2 | 1 |  |  |
| lost_calls (called functions no longer shown) | 0 | 0 |  |  |
| lost_events (events no longer shown) | 0 | 0 |  |  |
| lost_errors (custom errors no longer shown) | 3 | 2 |  |  |
| lost_forms (decoded forms (Array(len=...)) no longer shown) | 0 | 0 |  |  |

| also | total before | total after |
|---|---|---|
| lines | 1704173 | 1699590 |
| while | 17244 | 16877 |

## The texts with the most regressions

- c00673: 4 (lost_strings 2, raw_fn 2)
- c00971: 4 (lost_errors 2, ptr_diff 1, inline_gas 1)
- c00760: 2 (long 2)
- c00951: 2 (long 1, rounded 1)
- c00616: 1 (lazy_safemath2 1)
- c00780: 1 (lost_errors 1)
- c00861: 1 (long 1)
- c00884: 1 (raw_args 1)
- c00966: 1 (long 1)

