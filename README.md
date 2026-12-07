# Panoramix after Gilectomy

An EVM decompiler in C++23: a high-level re-implementation of
[panoramix](https://github.com/palkeo/panoramix) (and of its former x86-64
assembly port, which is in this repository's history, before the commit
"Remove the assembly port"). It takes bytecode (a file of hex, standard
input, an address fetched from a node, or the hex itself) and prints the
contract's functions in panoramix's language; the functions of a contract
are decompiled on standard threads sharing one read-only loader, the
integers are GMP's, the parsers are Ragel machines, and every stage's
result is checked by execution against evmone.

    make -j2                       # g++-14, ragel 6.10, GMP, liblzma, python3 headers (BUILD.md)
    build/pancxx build-db abi_dump.xz      # once: the signature database
    build/pancxx decompile contract.hex [-j threads] [--function name] [--no-color] [--json]
                                        [-v level] [--verbose] [--explain] [--repr] [--returns]
                                        [--timeout factor] [--max-memory MiB] [--exact-memory]
    build/pancxx disasm contract.hex
    make check                     # the unit tests, the python tests, the validation by execution
    make readability               # the readability of the decompiled corpora against its baselines

From python: `import panoramix_cxx` (the module in `build/`).

`--max-memory` and `--timeout` set PANORAMIX_MAX_MEMORY (MiB per function, 0
none) and PANORAMIX_TIMEOUT (a factor of the time limits, 0 none) for the run.

- `AGENTS.md`: the rules every worker follows.
- `BUILD.md`: the build, the tests and the readability check.
- `DESIGN.md`: how it works.
- `corpus/`: the compiled contracts and the manual review's reports.
