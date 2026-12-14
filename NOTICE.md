# Notice

## Android dm-bow

`upstream/dm-bow.c` and `src/dm-bow.c` come from Android's `kernel/common` repository at commit `58e1a36bc54cdd07a88ad6196c92340ba2797a9f` (`drivers/md/dm-bow.c`):

> Copyright (C) 2018 Google Limited.
> This file is released under the GPL.

The kernel module declares `MODULE_LICENSE("GPL")`. This fork uses GPL-2.0-only, the Linux kernel default. The full text is in `LICENSES/GPL-2.0.txt`. The KUnit tests in `kunit/` include `src/dm-bow.c` and use the same licence.

## Android vold

`upstream/Checkpoint.cpp` comes from AOSP `platform/system/vold` at commit `5caf840c13bf9939fbfa3ae12e8d8523d349ca78`. `src/restore.inc` starts as lines 436–796 of that file:

> Copyright (C) 2018 The Android Open Source Project
> Licensed under the Apache License, Version 2.0.

The full text is in `LICENSES/Apache-2.0.txt`. No `NOTICE` file exists in `platform/system/vold` at that commit.

## Telosnex

Telosnex modified `src/dm-bow.c` and `src/restore.inc`, and wrote `src/bow-recover.cpp`, `src/adapter.cpp`, `kunit/` and `recovery_test/` in 2026. Each file keeps the licence of the code it is derived from or includes: GPL-2.0-only for the kernel module and its tests, and Apache-2.0 for the recovery code and its tests.

Compare `src/` with `upstream/` to see every change.
