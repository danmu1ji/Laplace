# PGO profile (Clang, Windows)

`laplace.profdata` is an indexed LLVM profile that CMake passes to Windows Clang
builds of the mod through `-fprofile-instr-use` (`LAPLACE_PGO`, default ON). Other
platforms and non-Clang compilers build without it. It only guides inlining and
block layout: FP flags (`-ffp-contract=off`, `-fno-fast-math`) and the CPU baseline
are unchanged.

The profile holds **MSVC-ABI names**, so it must be trained with a Windows-target
binary. A profile trained with a Linux `apsim` matches nothing in the mod.

Names of functions in anonymous namespaces include a hash of the source file's
full path, so they never match outside the checkout that trained the profile
(about 520 of 2,260 functions, mostly the CLI's level parser and area triggers).
Search speed measured the same with and without them.

## Training data

`training_set.json` lists the 32 solve jobs used to build the profile. The levels
are disjoint from `bench/suite.json`: ten trigger-heavy levels, ten large levels,
ten ordinary levels and two high-TPS levels. Each solve runs with `--threads 1
--beam 200`, a per-level simulated-tick budget and a single tuning setting
(`--tps`). The instrumented binary's `test` command is run once as well. The
level exports themselves are not in the repository; point `train.py` at a local
export directory containing `<level_id>.objects.jsonl`.

The profile covers `sim/` and `tools/apsim.cpp` — the same search, physics,
collision and trigger code the mod links. Mod-only UI glue is not exercised by
apsim and is simply left unprofiled.

## Regenerating

Build an instrumented Windows `apsim.exe` with the CI compile flags (on Windows, or
cross-compiled with a Windows SDK and run under Wine):

```sh
clang++ --target=x86_64-pc-windows-msvc -std=gnu++23 -O2 -DNDEBUG -D_DLL -D_MT \
    -Xclang --dependent-lib=msvcrt -ffp-contract=off -fno-fast-math \
    -fprofile-instr-generate -fuse-ld=lld sim/*.cpp tools/apsim.cpp -o apsim_instr.exe
python3 tools/pgo/train.py --apsim apsim_instr.exe \
    --levels /path/to/levels --out tools/pgo/laplace.profdata
# under Wine, add: --wine /path/to/wine --wineprefix /path/to/prefix
```

`--skip-missing` trains on a partial export corpus and `--profdata` selects the
`llvm-profdata` used to merge.

Refresh it after large changes to hot sim code. A function whose control flow has
changed is built without profile data (results are unaffected) and the build log
shows `profile data may be out of date`. New or renamed functions are unprofiled
silently. A CI LLVM with a new profile format version disables PGO with a CMake
warning. The committed profile was written by LLVM 23. Each refresh adds about
150 KB (compressed) to the repository history.
