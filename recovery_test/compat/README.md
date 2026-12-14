# Released recovery versions

Each file here is the `src/restore.inc` of a dm-bow commit that a Telosnex release ships. The B04 suite (`b04_versions.cpp`) runs each one against the current `src/restore.inc`. Do not edit these files.

| File | dm-bow commit | Log format | Progress tag | Journal | Shipped by |
| --- | --- | --- | --- | --- | --- |
| `f1a9ce0.inc` | `f1a9ce00610f545af8e01671b6054ccef7fe0015` | 3.0 | `WOB1` | `SCR1` | Telosnex `checkpoint.lock.json` (first release with checkpoints) |

When Telosnex pins a new commit whose `src/restore.inc` differs from every file here, add it: `git show <commit>:src/restore.inc > recovery_test/compat/<short commit>.inc`, and add a row. Its SHA-256 must match `files."restore.inc"` in the lock. Remove a file only when no card in the field can still have that version in a slot.

## What the formats promise

The on-disk data has three version marks. Recovery accepts exactly one value of each and refuses every other value with exit 22, before any write:

- The log head: `header_version` (0x0300). The driver writes it.
- Progress pages that recovery writes into block 0: the tag `WOB1` in the page seal.
- The restore journal: the trailer magic `SCR1`.

So no version field is missing. A version that does not know a format stops the boot; it does not guess.

Two slots can hold different versions. The previous slot restores a log that the trial slot's driver wrote, and a restore that one version started can be finished by another, for example after the system partitions are repaired with a newer release. The rules:

1. A change to any of the three formats needs a new mark value. Never change the bytes under an old value.
2. Before a driver writes a new log format, a release whose recovery reads both formats must be settled on the card. Otherwise a failed trial stops at boot instead of rolling back. Telosnex must check this before it starts a checkpoint trial.
3. A new recovery must keep reading every progress page and journal that a version in `compat/` writes, because it can resume their restore. B04 checks this.
