# Readability: logs/cr1_texts -> build/readability/texts

861 texts compared (0 only in the old set, 0 only in the new).
5 regressions in 2 texts.
0 allow lines no regression needs, 0 whose count can go down.

| rule | regressions | texts | total before | total after |
|---|---|---|---|---|
| raw_revert (reverts printed as raw memory) | 0 | 0 | 2044 | 2011 |
| raw_return (returns printed as raw memory) | 0 | 0 | 528 | 527 |
| raw_args (calls' arguments holding raw memory) | 0 | 0 | 1530 | 1514 |
| raw_fn (calls whose function is a memory slice) | 0 | 0 | 14 | 14 |
| raw_log (events whose data hold raw memory) | 0 | 0 | 293 | 289 |
| ptr_diff (differences of free-pointer reads left unfolded) | 0 | 0 | 1674 | 1674 |
| raw_stor (storage keys or hashes of raw memory) | 0 | 0 | 943 | 826 |
| split_args (arguments split in byte slices) | 0 | 0 | 32 | 32 |
| copy_loops (memory copies left as loops) | 0 | 0 | 4305 | 4285 |
| while_true (`while True` loops) | 0 | 0 | 384 | 384 |
| labels (loop labels (continue loopN)) | 0 | 0 | 56 | 56 |
| unused_gas (GAS reads nothing uses) | 0 | 0 | 3 | 3 |
| offset_loop (loop variables carried as an offset of a hash) | 0 | 0 | 0 | 0 |
| partial_store (stores of the 28 bytes after a selector) | 0 | 0 | 43 | 43 |
| raw_error (Error(string) reverts printed word by word) | 0 | 0 | 728 | 728 |
| inline_gas (GAS read inside an expression) | 0 | 0 | 306 | 306 |
| time_const (big constants factored by a time unit) | 0 | 0 | 0 | 0 |
| rotated (rotated loops (while _x + 1 != N)) | 0 | 0 | 0 | 0 |
| identity (unused identity-precompile copies) | 0 | 0 | 65 | 65 |
| odd_hex (words printed with 63 hex digits) | 0 | 0 | 0 | 0 |
| long (lines over 240 characters) | 1 | 1 | 3362 | 3363 |
| rounded (lines with four or more rounded lengths) | 0 | 0 | 1655 | 1639 |
| mem_writes (raw memory writes) | 0 | 0 | 109080 | 108777 |
| depth (the deepest nesting) | 0 | 0 | 9849 | 9850 |
| mean_depth (the mean nesting, in hundredths of a level) | 0 | 0 |  |  |
| chars (the function's size in characters) | 0 | 0 | 23466497 | 23480109 |
| structs (`def storage` lines with a struct) | 0 | 0 | 115 | 115 |
| cut (paths cut: abort lines, ifs whose other side falls through to one) | 0 | 0 | 1 | 1 |
| silent (paths cut that fall through to an abort far from their test) | 0 | 0 | 0 | 0 |
| lazy_safemath2 (lines whose first SafeMath call follows an `and` / `or`) | 0 | 0 | 6 | 6 |
| event_piece_name (an event's input named on a piece of its data that isn't a word) | 0 | 0 | 0 | 0 |
| event_listed_names (an event's names in its signature, its values listed after it) | 0 | 0 | 0 | 0 |
| stor_fixed (`def storage`: fixed arrays of no length a slot names (stor<N>)) | 0 | 0 | 83 | 83 |
| hashed_decl (`def storage` mappings named after a hashed slot) | 0 | 0 | 5 | 5 |
| error_in_bytes (reverts of a constant ending with zero bytes, then memory) | 0 | 0 | 0 | 0 |
| sm_same_operands (SafeMath product checks of a * b / a against a) | 0 | 0 | 0 | 0 |
| packed_reads (packed elements read as masks of their slot) | 0 | 0 | 4 | 4 |
| packed_writes (packed elements written as their slot's word) | 0 | 0 | 0 | 0 |
| slot_arith (fields written as whole-slot arithmetic) | 0 | 0 | 12 | 12 |
| addr_slice (address words read as 12 zero bytes and a 20-byte memory slice) | 0 | 0 | 0 | 0 |
| dec_bytes (numbers of fewer than 32 bytes written to memory in decimal) | 0 | 0 | 0 | 0 |
| xor_select2 (branchless selects printed as xor arithmetic) | 0 | 0 | 4 | 4 |
| abs_xor (absolute values of signed words printed as an xor of their sign) | 0 | 0 | 0 | 0 |
| byte_chain (bytes of memory read one by one and or'ed) | 0 | 0 | 0 | 0 |
| slice_check2 (slices at the top of a word as products or shifts) | 2 | 1 | 479 | 481 |
| neg_test (zero tests of a negated sum) | 0 | 0 | 20 | 20 |
| or_selector (selectors OR'ed with the word written after them) | 0 | 0 | 0 | 0 |
| args_cut (call arguments cut where overlapping stores wrote them) | 0 | 0 | 0 | 0 |
| distributed (sums whose neighbouring products share a factor) | 0 | 0 | 0 | 0 |
| text_word (a length, then its text as a hex word) | 0 | 0 | 94 | 94 |
| slot_first_header (`def storage` headers of a language (every mapping slot first)) | 0 | 0 | 0 | 0 |
| lost_strings (revert strings no longer shown) | 2 | 1 |  |  |
| lost_calls (called functions no longer shown) | 0 | 0 |  |  |
| lost_events (events no longer shown) | 0 | 0 |  |  |
| lost_errors (custom errors no longer shown) | 0 | 0 |  |  |
| lost_forms (decoded forms (Array(len=...)) no longer shown) | 0 | 0 |  |  |

| also | total before | total after |
|---|---|---|
| lines | 465446 | 464848 |
| while | 7019 | 7002 |

## The texts with the most regressions

- 0x032_Exchange: 4 (lost_strings 2, slice_check2 2)
- accoun070_EntryPointSimulations: 1 (long 1)

