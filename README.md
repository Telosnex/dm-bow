# dm-bow

A maintained fork of Android's dm-bow device-mapper target and its recovery helper.

dm-bow takes a block-level checkpoint of a filesystem. While a checkpoint is active, it copies each block that is about to change into free space and logs where the copy is. A later commit keeps the new data. A restore puts every copied block back, so the filesystem returns to its state when the checkpoint started.

Telosnex uses it on Raspberry Pi devices to roll the `/data` ext4 volume back when an OS update fails. It runs under LUKS2 or on a plain partition.

## Changes from Android

The fork keeps Android's model and adds protection against power loss and errors:

- Log format 3.0. Every head page has a checksum and a sequence number. A mirror copy of the head is written and flushed before block 0, so a torn head write is repaired from the mirror.
- Activation writes a 512-byte locator sector before it rewrites block 0. The driver refuses lower devices with logical blocks larger than 512 bytes.
- Reserved space covers a whole write, including log rollover, before any part of it starts. A commit is refused while any write has failed during the checkpoint (`bow/refused`).
- Corrected error paths, locking, allocation flags, discard handling and table replacement.
- No lower-device ioctls are passed through.

The recovery helper, `bow-recover`, restores a checkpoint offline:

- It checks the whole log in memory before it writes, and a dry run (`--plan`) or a refusal never writes.
- Writes to block 0 go through a two-slot journal, so a cut restore resumes to the same result.
- `--finish-block0` and `--finish-commit` complete the final block 0 write after a power cut.

## Layout

| Path | Contents | Licence |
| --- | --- | --- |
| `src/dm-bow.c` | The device-mapper target (Linux kernel module) | GPL-2.0-only |
| `src/restore.inc`, `src/bow-recover.cpp` | Recovery code and command-line helper | Apache-2.0 |
| `src/adapter.cpp` | Minimal wrapper for test VMs | Apache-2.0 |
| `upstream/` | Unchanged Android sources, for comparison | As each file says |
| `kunit/` | KUnit tests (`dm-bow-test.c` includes the driver) | GPL-2.0-only |
| `recovery_test/` | Host tests for the recovery code | Apache-2.0 |

See `NOTICE.md` for attribution.

## Build

The module builds against the matching kernel headers:

```sh
make -C /lib/modules/$(uname -r)/build M=$PWD/src modules
```

`src/dm-bow.c` uses the private headers `dm.h` and `dm-core.h` from the kernel's `drivers/md/` directory, so add them to the build directory (`src/`) first.

The helper builds with any C++17 compiler on Linux:

```sh
g++ -std=c++17 -O2 -o bow-recover src/bow-recover.cpp
```

## Tests

```sh
dart kunit/run.dart        # KUnit in an arm64 QEMU VM, 16 KiB pages (needs Docker, QEMU and Dart)
recovery_test/run.sh       # recovery host tests (needs Docker)
```

`upstream/dm-bow.c` is Android's driver, kept for comparison. The KUnit tests use fields that only our fork has, so they do not build against it.

The KUnit VM uses HVF on macOS. On arm64 Linux it uses KVM when `/dev/kvm` can be opened, otherwise TCG (`-cpu max`, slower but still 16 KiB pages). `KUNIT_ACCEL=hvf|kvm|tcg` overrides the choice.

Telosnex also tests the module with the stock Raspberry Pi kernel in VMs, including crash replay with power cuts at every write. Those tests depend on the Telosnex image and are not in this repository.

To move to a new kernel, follow `KERNEL_UPGRADE.md`.

## CI

GitHub Actions runs both test sets on every push and pull request (`.github/workflows/ci.yml`), on `ubuntu-24.04-arm`. The KUnit builder image, which holds the built kernel tree, is cached under its tag, a hash of every pinned input (`dart kunit/run.dart --builder-key`). The recovery test image is cached the same way.

A weekly job (`.github/workflows/upstream_watch.yml`, also started by hand) runs `dart upstream/watch.dart`. It fails when Android changes `drivers/md/dm-bow.c` on `android-mainline` or `Checkpoint.cpp` on vold `main`. The recorded hashes are in `upstream/watch.json`. After reviewing a change, port what is needed, update the copy in `upstream/`, and record the new hash.

## Status

Tested in VMs only. It has not yet run on Raspberry Pi hardware.
