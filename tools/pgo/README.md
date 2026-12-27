# PGO profile (Clang)

`laplace.profdata` is an indexed LLVM profiling profile used by CMake through
`-fprofile-instr-use`. `LAPLACE_PGO` is ON by default for Clang compilers on every
platform; non-Clang builds and builds where the profile cannot be read fall back
cleanly without PGO. `LAPLACE_LTO` enables thin LTO and is also ON by default.

The profile only guides layout, inlining and block placement. All existing strict
floating-point flags (`-ffp-contract=off`, `-fno-fast-math` / `/fp:precise`) stay
in place, and no `-march`/CPU feature level is raised, so the generated code is
bit-exact and runs on the same CPUs as before.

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

Build an instrumented `apsim` from the same sources, run the jobs, merge them,
and commit the resulting `laplace.profdata`:

```sh
# Linux (clang++), native run
clang++ -std=c++23 -O2 -ffp-contract=off -fno-fast-math -pthread \
    -fprofile-instr-generate sim/*.cpp tools/apsim.cpp -o /tmp/apsim_instr
python3 tools/pgo/train.py --apsim /tmp/apsim_instr \
    --levels /path/to/levels --out tools/pgo/laplace.profdata --jobs 4

# Windows cross-build with clang-cl/lld-link (same flags as above; link the LLVM
# profile runtime from <llvm>/lib/clang/<ver>/lib/windows with /libpath:<dir>)
# then run from Wine on Linux:
python3 tools/pgo/train.py --apsim apsim_instr.exe \
    --levels /path/to/levels --out tools/pgo/laplace.profdata \
    --wine /path/to/wine --wineprefix /path/to/prefix
```

On native Windows, pass `--apsim` and `--levels` with normal Windows paths and
omit `--wine`. `--skip-missing` lets you train on a partial export corpus.
`--profdata` selects the `llvm-profdata` executable used for `merge`.

The committed profile was merged by LLVM 23 (index version 14) and CI's
`choco upgrade llvm` installs LLVM 23. If a future compiler bumps the profile
format version, CMake's configure-time probe detects that the profile is
unreadable and builds without PGO instead of failing; refresh the profile with
that compiler when convenient (and after large hot-code changes so function
hashes keep matching).

## Allocator

No replacement allocator is wired in. A Linux `LD_PRELOAD` test with jemalloc
on the PGO+LTO build was mixed (about -4% to +7% CPU across levels, no reliable
win), and changing the CRT/allocator inside a DLL that exchanges heap objects
with Geode would add an ABI hazard for no measured gain.
