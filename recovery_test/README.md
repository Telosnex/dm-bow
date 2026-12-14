# Recovery host tests

Run all suites from the repository root:

```sh
recovery_test/run.sh [F01 seed count]
```

The script builds a pinned arm64 Debian image and runs these suites without
network access:

| Suite | File | Checks |
| --- | --- | --- |
| B01 | `recovery_test.cpp` | Log validation, damaged or short reads, plan and finish modes |
| B02 | `b02_replay.cpp` | Replay order, a power cut at every write and flush |
| F01 | `f01_replay.cpp` | Random log chains against an in-memory model |
| D13 | `d13_mirror.cpp` | Torn driver heads, any subset of 512-byte sectors |
| R03 | `r03_journal.cpp` | Recovery journal cuts; no write on a dry run or refusal |
| D05 | `d05_replay.cpp` | Two live block-0 moves in one trial, across a log rollover, with R03's cuts |
| B04 | `b04_versions.cpp` | Each released recovery in `compat/` against the current one, both ways: same result, a cut by one resumed by the other, refusal of unknown formats |

B04 runs once for each file in `compat/`. See `compat/README.md` for the version rules.

Set `RESTORE_SOURCE=upstream/...` to run the suites against another copy of
`restore.inc`. The tests use only temporary, unlinked disk image files.
