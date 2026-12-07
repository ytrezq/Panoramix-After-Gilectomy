# Readability: /home/claude/panoramix-after-gilectomy/build/readability/review -> logs/o4_rev

68 texts compared (322 only in the old set, 0 only in the new).
1201 regressions in 60 texts.
0 allow lines no regression needs, 0 whose count can go down.

| rule | regressions | texts | total before | total after |
|---|---|---|---|---|
| raw_revert (reverts printed as raw memory) | 101 | 36 | 641 | 1713 |
| raw_return (returns printed as raw memory) | 136 | 53 | 43 | 250 |
| raw_args (calls' arguments holding raw memory) | 103 | 33 | 1415 | 2344 |
| raw_fn (calls whose function is a memory slice) | 1 | 1 | 0 | 2 |
| raw_log (events whose data hold raw memory) | 60 | 26 | 249 | 378 |
| ptr_diff (differences of free-pointer reads left unfolded) | 217 | 60 | 658 | 3470 |
| raw_stor (storage keys or hashes of raw memory) | 23 | 13 | 515 | 570 |
| split_args (arguments split in byte slices) | 0 | 0 | 18 | 18 |
| copy_loops (memory copies left as loops) | 103 | 37 | 1144 | 1778 |
| while_true (`while True` loops) | 0 | 0 | 58 | 58 |
| labels (loop labels (continue loopN)) | 0 | 0 | 6 | 6 |
| unused_gas (GAS reads nothing uses) | 0 | 0 | 3 | 3 |
| offset_loop (loop variables carried as an offset of a hash) | 0 | 0 | 0 | 0 |
| partial_store (stores of the 28 bytes after a selector) | 0 | 0 | 0 | 0 |
| raw_error (Error(string) reverts printed word by word) | 0 | 0 | 435 | 346 |
| inline_gas (GAS read inside an expression) | 0 | 0 | 37 | 37 |
| time_const (big constants factored by a time unit) | 0 | 0 | 0 | 0 |
| rotated (rotated loops (while _x + 1 != N)) | 0 | 0 | 0 | 0 |
| identity (unused identity-precompile copies) | 0 | 0 | 0 | 0 |
| odd_hex (words printed with 63 hex digits) | 0 | 0 | 0 | 0 |
| long (lines over 240 characters) | 0 | 0 | 2818 | 2706 |
| rounded (lines with four or more rounded lengths) | 0 | 0 | 506 | 431 |
| mem_writes (raw memory writes) | 103 | 43 | 54534 | 59516 |
| depth (the deepest nesting) | 0 | 0 | 5182 | 5189 |
| mean_depth (the mean nesting, in hundredths of a level) | 1 | 1 |  |  |
| chars (the function's size in characters) | 20 | 17 | 13651754 | 14062260 |
| structs (`def storage` lines with a struct) | 0 | 0 | 93 | 92 |
| cut (paths cut: abort lines, ifs whose other side falls through to one) | 0 | 0 | 0 | 0 |
| silent (paths cut that fall through to an abort far from their test) | 0 | 0 | 0 | 0 |
| lazy_safemath2 (lines whose first SafeMath call follows an `and` / `or`) | 0 | 0 | 29 | 24 |
| event_piece_name (an event's input named on a piece of its data that isn't a word) | 0 | 0 | 0 | 0 |
| event_listed_names (an event's names in its signature, its values listed after it) | 0 | 0 | 0 | 0 |
| stor_fixed (`def storage`: fixed arrays of no length a slot names (stor<N>)) | 0 | 0 | 0 | 0 |
| hashed_decl (`def storage` mappings named after a hashed slot) | 0 | 0 | 7 | 7 |
| error_in_bytes (reverts of a constant ending with zero bytes, then memory) | 0 | 0 | 0 | 0 |
| sm_same_operands (SafeMath product checks of a * b / a against a) | 0 | 0 | 0 | 0 |
| packed_reads (packed elements read as masks of their slot) | 1 | 1 | 173 | 175 |
| packed_writes (packed elements written as their slot's word) | 0 | 0 | 0 | 0 |
| slot_arith (fields written as whole-slot arithmetic) | 0 | 0 | 4 | 4 |
| addr_slice (address words read as 12 zero bytes and a 20-byte memory slice) | 0 | 0 | 0 | 0 |
| dec_bytes (numbers of fewer than 32 bytes written to memory in decimal) | 0 | 0 | 0 | 0 |
| xor_select2 (branchless selects printed as xor arithmetic) | 0 | 0 | 5 | 5 |
| abs_xor (absolute values of signed words printed as an xor of their sign) | 0 | 0 | 0 | 0 |
| byte_chain (bytes of memory read one by one and or'ed) | 0 | 0 | 7 | 0 |
| slice_check2 (slices at the top of a word as products or shifts) | 0 | 0 | 100 | 100 |
| neg_test (zero tests of a negated sum) | 0 | 0 | 23 | 23 |
| or_selector (selectors OR'ed with the word written after them) | 0 | 0 | 5 | 5 |
| args_cut (call arguments cut where overlapping stores wrote them) | 0 | 0 | 0 | 0 |
| distributed (sums whose neighbouring products share a factor) | 0 | 0 | 0 | 0 |
| text_word (a length, then its text as a hex word) | 0 | 0 | 93 | 93 |
| slot_first_header (`def storage` headers of a language (every mapping slot first)) | 0 | 0 | 0 | 0 |
| lost_strings (revert strings no longer shown) | 73 | 29 |  |  |
| lost_calls (called functions no longer shown) | 117 | 36 |  |  |
| lost_events (events no longer shown) | 0 | 0 |  |  |
| lost_errors (custom errors no longer shown) | 60 | 20 |  |  |
| lost_forms (decoded forms (Array(len=...)) no longer shown) | 82 | 48 |  |  |

| also | total before | total after |
|---|---|---|
| lines | 232615 | 248367 |
| while | 3863 | 4347 |

## The texts with the most regressions

- c00683: 62 (ptr_diff 9, raw_return 7, lost_calls 7, copy_loops 7, lost_errors 6, raw_revert 6, raw_args 6, lost_strings 5, raw_log 4, mem_writes 3, lost_forms 2)
- c00900: 61 (ptr_diff 10, raw_return 9, lost_calls 8, raw_args 8, mem_writes 8, copy_loops 6, raw_revert 4, lost_forms 2, lost_strings 2, chars 2, raw_log 1, raw_stor 1)
- c00818: 60 (ptr_diff 10, raw_return 9, lost_calls 8, raw_args 8, copy_loops 8, mem_writes 7, raw_revert 4, lost_forms 2, lost_strings 2, raw_log 1, raw_stor 1)
- c00986: 55 (lost_calls 8, raw_revert 8, raw_args 8, ptr_diff 8, lost_errors 6, raw_return 6, mem_writes 6, raw_log 4, packed_reads 1)
- c00749: 54 (ptr_diff 8, raw_return 6, lost_calls 6, copy_loops 6, lost_errors 5, raw_revert 5, raw_args 5, lost_strings 4, raw_log 4, mem_writes 3, lost_forms 2)
- c00735: 53 (ptr_diff 8, raw_return 6, lost_calls 6, copy_loops 6, lost_errors 5, raw_revert 5, raw_args 5, lost_strings 4, raw_log 4, lost_forms 2, mem_writes 2)
- c00739: 53 (ptr_diff 8, raw_return 6, lost_calls 6, copy_loops 6, lost_errors 5, raw_revert 5, raw_args 5, lost_strings 4, raw_log 4, lost_forms 2, mem_writes 2)
- c00744: 53 (ptr_diff 8, raw_return 6, lost_calls 6, copy_loops 6, lost_errors 5, raw_revert 5, raw_args 5, lost_strings 4, raw_log 4, lost_forms 2, mem_writes 2)
- c00816: 53 (ptr_diff 8, raw_return 6, lost_calls 6, copy_loops 6, lost_errors 5, raw_revert 5, raw_args 5, lost_strings 4, raw_log 4, lost_forms 2, mem_writes 2)
- c00678: 35 (ptr_diff 9, raw_return 7, lost_forms 5, mem_writes 4, lost_errors 3, raw_revert 3, copy_loops 1, raw_log 1, lost_calls 1, raw_stor 1)
- c00725: 30 (lost_forms 5, raw_return 5, ptr_diff 5, lost_calls 3, raw_args 3, copy_loops 3, lost_errors 2, raw_revert 2, raw_log 2)
- c00875: 28 (lost_calls 4, ptr_diff 4, lost_strings 3, raw_args 3, lost_forms 3, mem_writes 3, raw_revert 2, raw_log 2, copy_loops 2, raw_return 1, chars 1)
- c00616: 27 (ptr_diff 4, lost_strings 3, lost_calls 3, raw_revert 3, raw_args 3, raw_stor 3, mem_writes 3, raw_return 2, lost_forms 1, lost_errors 1, raw_log 1)
- c00643: 27 (ptr_diff 6, lost_forms 3, raw_return 3, raw_log 3, mem_writes 3, lost_calls 2, lost_errors 2, raw_args 2, raw_stor 2, raw_revert 1)
- c00712: 27 (mem_writes 5, lost_strings 3, lost_calls 3, raw_revert 3, raw_args 3, ptr_diff 3, copy_loops 3, chars 3, raw_return 1)
- c00792: 27 (lost_calls 4, ptr_diff 4, lost_strings 3, raw_args 3, mem_writes 3, lost_forms 2, raw_revert 2, raw_log 2, copy_loops 2, raw_return 1, chars 1)
- c00658: 22 (ptr_diff 4, raw_revert 3, lost_calls 2, lost_errors 2, raw_args 2, mem_writes 2, raw_stor 2, lost_forms 1, raw_return 1, lost_strings 1, copy_loops 1, chars 1)
- c00661: 22 (ptr_diff 4, raw_revert 3, lost_calls 2, lost_errors 2, raw_args 2, mem_writes 2, raw_stor 2, lost_forms 1, raw_return 1, lost_strings 1, copy_loops 1, chars 1)
- c00856: 22 (ptr_diff 4, raw_revert 3, lost_calls 2, lost_errors 2, raw_args 2, mem_writes 2, raw_stor 2, lost_forms 1, raw_return 1, lost_strings 1, copy_loops 1, chars 1)
- c00905: 22 (raw_return 4, mem_writes 4, lost_forms 3, ptr_diff 3, copy_loops 2, lost_strings 1, lost_calls 1, raw_revert 1, raw_fn 1, raw_stor 1, chars 1)
- c00969: 21 (ptr_diff 4, raw_revert 3, lost_calls 2, lost_errors 2, raw_args 2, mem_writes 2, raw_stor 2, lost_forms 1, raw_return 1, lost_strings 1, copy_loops 1)
- c00981: 21 (ptr_diff 4, raw_revert 3, lost_calls 2, lost_errors 2, raw_args 2, mem_writes 2, raw_stor 2, lost_forms 1, raw_return 1, lost_strings 1, copy_loops 1)
- c00659: 20 (ptr_diff 3, lost_strings 2, lost_calls 2, lost_errors 2, raw_revert 2, raw_args 2, raw_log 2, mem_writes 2, lost_forms 1, raw_return 1, copy_loops 1)
- c00606: 18 (lost_forms 3, raw_return 3, ptr_diff 3, lost_strings 1, lost_calls 1, raw_revert 1, raw_args 1, raw_log 1, copy_loops 1, mem_writes 1, mean_depth 1, chars 1)
- c00906: 18 (lost_strings 3, lost_calls 2, raw_revert 2, raw_args 2, raw_log 2, ptr_diff 2, copy_loops 2, mem_writes 2, chars 1)
- c00907: 18 (lost_strings 3, lost_calls 2, raw_revert 2, raw_args 2, raw_log 2, ptr_diff 2, copy_loops 2, mem_writes 2, chars 1)
- c00918: 18 (lost_strings 3, lost_calls 2, raw_revert 2, raw_args 2, raw_log 2, ptr_diff 2, copy_loops 2, mem_writes 2, chars 1)
- c00926: 18 (lost_strings 3, lost_calls 2, raw_revert 2, raw_args 2, raw_log 2, ptr_diff 2, copy_loops 2, mem_writes 2, chars 1)
- c00927: 18 (lost_strings 3, lost_calls 2, raw_revert 2, raw_args 2, raw_log 2, ptr_diff 2, copy_loops 2, mem_writes 2, chars 1)
- c00928: 18 (lost_strings 3, lost_calls 2, raw_revert 2, raw_args 2, raw_log 2, ptr_diff 2, copy_loops 2, mem_writes 2, chars 1)

