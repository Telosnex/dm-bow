# Pinned upstream sources

These files are unchanged copies. Review only. Builds use `../src/`.

| File | Source | SHA-256 | License |
| --- | --- | --- | --- |
| `dm-bow.c` | Android `kernel/common` at `58e1a36bc54cdd07a88ad6196c92340ba2797a9f`, `drivers/md/dm-bow.c` | `d3a271aa0bb0416bc733e8e592f705834a27e98d4890c9aa37011c7dba68e60b` | GPL-2.0 |
| `Checkpoint.cpp` | AOSP `platform/system/vold` at `5caf840c13bf9939fbfa3ae12e8d8523d349ca78` | `73461c8fe1c328b48b094c489ac7279a3101ea02979c26349172eadb7dc2c439` | Apache-2.0 |

`../src/restore.inc` starts as lines 436–796 of `Checkpoint.cpp`.

To see every local change:

```bash
git diff --no-index upstream/dm-bow.c src/dm-bow.c
sed -n '436,796p' upstream/Checkpoint.cpp | git diff --no-index - src/restore.inc
```
