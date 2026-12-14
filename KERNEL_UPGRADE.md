# Kernel upgrade procedure

Use this procedure when Telosnex moves the Raspberry Pi kernel to a new version, and when this repository changes the kernel that its tests use. `dm-bow.ko` must be built for the exact kernel that ships. The driver uses private device-mapper headers, so a kernel change can break it without a build error.

CI is the gate. Do not pin a dm-bow commit in Telosnex unless the GitHub Actions run for that commit passed (`.github/workflows/ci.yml`: recovery host tests and KUnit).

## 1. Find what changed

1. Get the new Pi kernel version (for example `6.18.61+rpt-rpi-2712`) and the matching commit of https://github.com/raspberrypi/linux.
2. Compare the old and new kernels in `drivers/md/` and in the APIs that the driver uses:
   - the private headers `dm.h`, `dm-core.h`, `dm-ima.h` and `dm-stats.h` (`struct mapped_device`, `dm_disk`, `dm_kobject_holder`, `dm_kobject_release`, `dm_table_get_md`),
   - `include/linux/dm-bufio.h`, `include/linux/device-mapper.h`, `include/linux/bio.h` and `include/linux/blk_types.h`,
   - `drivers/md/dm.c` and `drivers/md/dm-bufio.c`, for changes in behavior with the same signature, such as bio splitting, flush order or dm-bufio caching.
3. Write down each change that affects the driver. A change in behavior with no compile error is the main risk. Add a KUnit case for it.

## 2. Move the test kernel

The KUnit tests build an upstream kernel.org kernel, not the Pi kernel, because the stock Pi kernel does not enable KUnit.

1. In `kunit/run.dart`, set `_kLinux` to the kernel.org release with the same version as the Pi kernel, and `_kLinuxSha256` to the SHA-256 of that archive. Get the hash from the archive that you downloaded, and compare it with `sha256sums.asc` on kernel.org.
2. The builder tag changes with the archive (`dart kunit/run.dart --builder-key`), so the first run builds a new builder image, and CI saves it under the new tag.
3. Compare the Pi kernel's private headers with the kernel.org headers of the same version. If they differ, KUnit does not test the Pi version of the difference. Write it down in the pull request, and make sure the Telosnex VM tests (step 5) cover it.

## 3. Rebuild and test

Run both test sets locally. Both need Docker, and KUnit also needs QEMU and Dart.

```sh
dart kunit/run.dart        # KUnit, arm64, 16 KiB pages
recovery_test/run.sh       # recovery host tests
```

Every KUnit suite must report `ok`, and every recovery suite must print `PASS`. Fix the driver for the new kernel in `src/dm-bow.c`, with a KUnit case for each fix. Push the branch. Continue only when CI passes.

If the on-disk format must change, read `recovery_test/compat/README.md` first. A kernel upgrade alone must not change the log, progress page or journal format.

## 4. Re-pin in Telosnex

In the Telosnex repository:

1. `dev/flutter_pi/image/os/packages/pi.lock.json`: update `linux-image-<ver>`, `linux-image-rpi-2712` and the `buildPackages` (`linux-headers-<ver>`, `linux-headers-<base>-common-rpi`, `linux-kbuild-<base>`). The build refuses headers whose version differs from the image.
2. `dev/flutter_pi/image/os/checkpoint/checkpoint.lock.json`:
   - `source.commit`: the dm-bow commit that passed CI,
   - `files`: the SHA-256 of `dm-bow.c`, `restore.inc` and `bow-recover.cpp` at that commit,
   - `kernel.version` and `kernel.linuxCommit`: the new Pi kernel,
   - `kernel.privateHeaders.base` and `files`: the private headers at the new commit, with their SHA-256.
3. If `restore.inc` changed, add the new version to `recovery_test/compat/` in this repository (see its README) in the same change.

The image build (`dev/flutter_pi/image/os/checkpoint/build.dart`) then stops if a file hash differs, if the headers' `.config` differs from the image's `/boot/config-<ver>`, if the module's vermagic is not the new version, if the kernel requires signed modules, or if the kernel has its own bow target.

## 5. Test the image

1. Build a checkpoint image (`TELOSNEX_CHECKPOINT=1`) and run the Telosnex host tests for the checkpoint: `dev/flutter_pi/image/os/test/checkpoint_test.dart` and `dev/flutter_pi/image/os/runtime/test/checkpoint_boot_test.dart`.
2. Run the VM tests with the stock Pi kernel: commit, rollback and power cuts at every write during activation, relocation, commit and restore. Their harness is in a private repository.
3. On a Pi, run the steps in `dev/flutter_pi/CHECKPOINT_HARDWARE_TEST.md`, at least one rollback and one commit, before the release goes to devices.

## 6. Release

A kernel update reaches the card as a normal trial: the new slot runs the new `dm-bow.ko`, and the old slot keeps its own driver and `bow-recover`. The old slot can restore a log that the new driver wrote only if the log format is the same (`recovery_test/compat/README.md`, rule 2). A kernel upgrade keeps the format, so this holds. B04 in `recovery_test/` checks that the released and current recovery versions can finish each other's restores.
