# Package 9: train7's texts read beside their sources (tranche 3, twenty contracts)

Texts: train7/review (tree 6193b52c5), sources: corpus/immunefi. "Wrong": the text says what the code
doesn't. "Missing": it hides what the code says. Numbers are counts on train7's texts (review / npm).
In work: this file grows as the reading goes on.

## Functions with fewer effects than in the base (effects.py): read one by one

Every function whose text has fewer storage writes, calls, events or creations than base12's (291 by
storage writes alone). Read so far, all right:

- c00441 upgrade (`create2` 3 -> 0): the arms of "no system config yet" are gone; line 167 of the text
  (`if not address(cd[_param1 + 4]): revert`) and the source's first check decide them.
- c00806, c00820, c00897 (transfer, delegate..): stores of a field's own value are gone (`x = x`).
- c01048, c01067: stores overwritten before anything reads them.
- c00090: names of variables, no store. c00428: a loop over one element unrolled.
- the names gone (render, updatenftgardenPercentage, requestPermissions) were wrong names of the
  database, refused now.

## Missing

### M1. A call's function is not said where its selector is written in the lines above it (4,349 calls in 188 texts / 490 in 42)

`mem[_1451] = 0x97bb3ce900..`, `mem[_1451 + 4] = stor205`, then `static call 0x10004 with: args
mem[mem[64] len _1451 - mem[64] + 36]`: the free pointer read again, or a place no floor is known of
(c00664). c01075 closeOrder: three calls in a row of the order's id, a stored text (`filledAmount`,
`setPreSignature`, `invalidateOrder`): `args mem[_7 + 608 len _39 - ..]`, since the two arms of the stored
text (short, long) end at two places. Of all calls with a function's name: 93,093 / 7,122.
Where the place can't be proven, the line that writes the selector could still say whose it is:
`mem[_27] = 0x70a0823100..00  # balanceOf(address account)` - a comment on a constant claims nothing of
the call. (Printer; the database is there already for `revert with`.)

### M2. A stored text's length read twice has two names, and its copy stays in memory (889 pairs in 157 texts / 112 in 32)

`_2 = trustedRemoteLookup[x].length`, the check of its encoding, `_3 = trustedRemoteLookup[x].length`, the
same check, `if _3: ..mem[160 len ..] = trustedRemoteLookup[x][0 len ..]`, then `sha3(mem[160 len _2])`, or
`args Array(len=_8, data=mem[ceil32(_1) + 288 len _8])` - `trustedRemoteLookup[x][all]` where the getter
has it (c01096 isTrustedRemote, sendOhm, lzReceive, getTrustedRemoteAddress; c01075 recoverAsset, closeOrder).
Nothing is stored between the two reads: they are one word.

## Reads worse than it could

- R1. A value written `c and x` where x is no truth value (5,631 lines in 497 texts): `_93 = not _92 and
  receiver`, then `args address(_93), _3` (c01075 recoverAsset, the source's `isSupported ? address(pool) :
  receiver`). Right as Python reads it; `receiver if not _92 else 0` is what the products by a flag are
  written as since T25.
- R2. A field stored twice with one value: `uint72(stor0[_475].field_176) = _10`, then `= uint72(_10)`, _10
  itself a uint72 (c00806 transfer, four times): the second store is of what the slot holds.
- R3. One bit tested as a field, `Mask(1, 1, _2)`, beside `& 5` for two (c01075 setSwapController: `if not
  Mask(1, 1, _2): revert with 0xad2d16a3, caller, _2, 2`): `_2 & 2`.
- R4. A short text as a call's argument: `getModuleForKeycode(bytes5)` with 0x4d494e5452000..: 'MINTR', as
  memory writes have it (`'salt mixer', Bytes(22, 0)`); `requireRole(bytes32 role, ..)` with
  0x6272696467655f61646d696e00..: 'bridge_admin' (c01096).

## Read whole beside the source: no wrong line

c00151 USDYbsa_Factory, c01042 GlobalIncentivesHelper, c01096 CrossChainBridge, c01075 SwapOperator.

c00565 L2AtomicTokenBridgeFactory, c01083 GmxTimelock, c01001 OneTokenFactory, c01000 Liquifier (ether.fi),
c00152 MapleWithdrawalManager (the last three in train8's texts); c01060 HomeAMB.

## Seen in these five: what reads worse than the source, and what became of it

- T1. `_1 = a or b`, `if _1:` - a condition in a line of its own, read by the next (18,300 places): written in
  the test (output/tests_read.cpp). `if _param2 > 500 * 10**6 or _param3 > 2 * 10**9: revert with ..` is the source's.
- T2. An if that only chooses a word (`votes = kind == 0 ? _votes : _props`, `isL2 ? a : b`, min, abs): four lines for
  one, 7,100 of them: `_3 = stor66.slot if delegationType else stor63.slot` (selects.cpp read_ifs). And an old
  SafeMath's `if a: v = SafeMath.mul(a, b) else: v = 0` (640): the call.
- T3. A result set, then returned: `_24 = x == y`, `return bool(_24)`; `_15 = 0`, `_17 = 0`, `return _15, _17`;
  `return Bytes(64, 0)`: `return x == y`, `return 0, 0`.
- T4. `_43 = 0`, then `_22 = _43 + n`: a variable that is one number (99 names in all): the number.
- S1 (package 7's ground, not taken). A tail written twice because one arm knows a value: c01083 setInPrivateTransferMode,
  `call .. args bool(_param2)`, stop / `args 0`: the source has the call once after the if.
- S2 (7's). A return of two words whose place differs by the arm, once the tails are joined: c00152 processExit,
  `mem[_66] = _63`, `return memory from mem[64] len _65 - mem[64]`: `return _29, _63` said it before the join.
- S3 (1's and 8's). c01001 admitModule: `isValidModuleType`'s five cases each hash a text built at the free pointer, whose
  place differs by the arm after it: `_45 = mem[64]`, `_47 = return_data.size + _45`, `require _47 - _48 >= 32`.
- S4 (8's). The old length of a text that is written over: `_14 = uint1(X)`, `_15 = X`, X written, then
  `((256 * (not _14) - 1 & _15) / 2 + 31) / 32`: 270 in 40 review texts, 147 in npm: `_15 = X.length`, `(_15 + 31) / 32`.
- P1. A parameter that is a struct with bytes in it is `array _param1` (c00565's L2RuntimeCode): every dynamic one is.
