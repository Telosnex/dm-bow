// SPDX-License-Identifier: GPL-2.0-only
// Runs the dm-bow KUnit tests in a small arm64 test kernel.
//
// The test kernel uses tinyconfig plus kunit/.kunitconfig, with 16 KiB pages
// to match the Pi 5 kernel. The stock Pi kernel does not enable KUnit. The VM
// Telosnex also checks the driver with the stock Pi kernel in its image VM
// tests.
//
// Usage: dart kunit/run.dart [dm-bow.c]
//        dart kunit/run.dart --builder-key
// The default driver is ../src/dm-bow.c. Pass another copy, for example
// ../upstream/dm-bow.c, to see a test fail before its fix. Every file in
// kunit/suites/ is built into the one test kernel. --builder-key prints the
// builder image tag and exits; CI uses it as its cache key.
//
// QEMU acceleration: HVF on macOS. On an arm64 Linux host, KVM when /dev/kvm
// can be opened, otherwise TCG with -cpu max, which also has 16 KiB pages.
// KUNIT_ACCEL=hvf|kvm|tcg overrides the choice.
//
// The Linux source archive is cached in $XDG_CACHE_HOME/dm-bow,
// ~/Library/Caches/dm-bow on macOS, or ~/.cache/dm-bow on Linux.
// The builder image holds a configured and built kernel tree, so a run only
// compiles the test file and links. The image is built once for each set of
// inputs (packages, Linux archive, .kunitconfig).
// At most _kSlots runs build at the same time (KUNIT_SLOTS overrides it).
// Other runs wait for a slot. On a 16-core Mac, one run takes about 4 s and
// 16 runs at once take about 9 s.
import 'dart:async';
import 'dart:convert';
import 'dart:ffi';
import 'dart:io';

const _kLinux =
    'https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-6.18.60.tar.xz';
const _kLinuxSha256 =
    '3c2f44ef6acc021a7ad444d9a2e6ec1ef488ff09368793d0004a6080f69d621e';
// The base image is pinned by digest and Debian packages come from one fixed
// snapshot date.
const _kBuilderBase =
    'debian:13.5-slim@sha256:28de0877c2189802884ccd20f15ee41c203573bd87bb6b883f5f46362d24c5c2';
const _kSnapshot = '20261120T000000Z';

const _kBuilderPackages =
    'bc bison build-essential ca-certificates flex libelf-dev libssl-dev '
    'xz-utils';
const _kTimeout = Duration(minutes: 2);
// TCG emulates every instruction, so the VM runs much slower.
const _kTcgTimeout = Duration(minutes: 10);
const _kSlots = 16;

// Builds the kernel tree in the builder image. The test file is empty, so
// a run compiles only the files it copies in.
const _kPrepare = r'''
set -e
echo "$LINUX_SHA256  /ctx/linux.tar.xz" | sha256sum -c --quiet -
mkdir /linux
cd /linux
tar -xJf /ctx/linux.tar.xz --strip-components 1
printf '\nconfig DM_BOW_KUNIT_TEST\n\tdef_bool y\n\tdepends on KUNIT && BLK_DEV_DM\n\tselect DM_BUFIO\n\tselect CRC32\n' >> drivers/md/Kconfig
printf '\nobj-$(CONFIG_DM_BOW_KUNIT_TEST) += dm-bow-test.o\n' >> drivers/md/Makefile
: > drivers/md/dm-bow-test.c
make -s tinyconfig
scripts/kconfig/merge_config.sh -m .config /ctx/.kunitconfig > /dev/null
make -s olddefconfig
missing=$(grep -Fvx -f .config /ctx/.kunitconfig || true)
if [ -n "$missing" ]; then echo "Config not applied: $missing"; exit 1; fi
make -s -j"$(nproc)" Image
''';

const _kBuild = r'''
sha256sum /builder-packages.txt
cd /linux
cp /in/dm-bow.c /in/kunit/dm-bow-test.c /in/kunit/suites.inc drivers/md/
cp /in/kunit/suites/*.c drivers/md/
make -s -j"$(nproc)" Image
cp arch/arm64/boot/Image /out/Image
''';

Future<void> main(List<String> args) async {
  if (args.length > 1) throw ArgumentError('Usage: run.dart [dm-bow.c]');
  final bow = File.fromUri(Platform.script).parent.parent;
  if (args.firstOrNull == '--builder-key') {
    stdout.writeln(await _builderTag(bow));
    return;
  }
  final accel = _accel();
  final driver = File(args.isEmpty ? '${bow.path}/src/dm-bow.c' : args.single);
  final cache = Directory(
    Platform.environment['XDG_CACHE_HOME'] != null
        ? '${Platform.environment['XDG_CACHE_HOME']}/dm-bow'
        : Platform.isMacOS
        ? '${Platform.environment['HOME']}/Library/Caches/dm-bow'
        : '${Platform.environment['HOME']}/.cache/dm-bow',
  )..createSync(recursive: true);
  final clock = Stopwatch()..start();
  void phase(String name) =>
      stderr.writeln('kunit: $name at ${clock.elapsedMilliseconds} ms');
  final builder = await _builder(cache, bow, () async {
    final linux = await _linux(cache);
    phase('linux archive checked');
    return linux;
  });
  phase('builder image ready');
  final slot = await _slot(cache);
  phase('slot acquired');
  final work = Directory.systemTemp.createTempSync('tnx-bow-kunit-');
  try {
    final input = Directory('${work.path}/in/kunit')
      ..createSync(recursive: true);
    driver.copySync('${work.path}/in/dm-bow.c');
    for (final name in ['.kunitconfig', 'dm-bow-test.c']) {
      File('${bow.path}/kunit/$name').copySync('${input.path}/$name');
    }
    final suites =
        Directory('${bow.path}/kunit/suites')
            .listSync()
            .whereType<File>()
            .where((f) => f.path.endsWith('.c'))
            .toList()
          ..sort((a, b) => a.path.compareTo(b.path));
    if (suites.isEmpty) throw StateError('No suites in kunit/suites');
    Directory('${input.path}/suites').createSync();
    final include = StringBuffer();
    for (final suite in suites) {
      final name = suite.uri.pathSegments.last;
      suite.copySync('${input.path}/suites/$name');
      include.writeln('#include "$name"');
    }
    File('${input.path}/suites.inc').writeAsStringSync(include.toString());
    final out = Directory('${work.path}/out')..createSync();
    final build = await Process.start('docker', [
      'run',
      '--rm',
      '-v',
      '${work.path}/in:/in:ro',
      '-v',
      '${out.path}:/out',
      '--platform',
      'linux/arm64',
      builder,
      'sh',
      '-ec',
      _kBuild,
    ], mode: .inheritStdio);
    if (await build.exitCode != 0) throw StateError('Test kernel build failed');
    phase('test kernel built');

    stderr.writeln('kunit: QEMU accel=$accel');
    final vm = await Process.start('qemu-system-aarch64', [
      '-machine',
      'virt,accel=$accel',
      '-cpu',
      accel == 'tcg' ? 'max' : 'host',
      '-smp',
      '2',
      '-m',
      '512',
      '-nodefaults',
      '-display',
      'none',
      '-monitor',
      'none',
      '-serial',
      'stdio',
      '-nic',
      'none',
      '-no-reboot',
      '-kernel',
      '${out.path}/Image',
      '-append',
      'console=ttyAMA0 panic=1 kunit_shutdown=poweroff',
    ]);
    final lines = <String>[];
    var results = false;
    final stdoutDone = vm.stdout
        .transform(utf8.decoder)
        .transform(const LineSplitter())
        .forEach((line) {
          lines.add(line);
          results = results || line.startsWith('KTAP version');
          if (results) stdout.writeln(line);
        });
    final stderrDone = vm.stderr.forEach(stderr.add);
    final timer = Timer(
      accel == 'tcg' ? _kTcgTimeout : _kTimeout,
      () => vm.kill(.sigkill),
    );
    final code = await vm.exitCode;
    phase('QEMU finished');
    timer.cancel();
    await Future.wait([stdoutDone, stderrDone]);

    // The top-level KTAP plan says how many suites must report. A panic
    // or a hang ends the output early: fewer top-level results than the plan.
    final plan = lines
        .map(RegExp(r'^1\.\.(\d+)$').firstMatch)
        .firstWhere((match) => match != null, orElse: () => null);
    final planned = plan == null ? 0 : int.parse(plan[1]!);
    final passed = lines.where(RegExp(r'^ok \d+ ').hasMatch).length;
    final failed = lines.any((line) => line.trimLeft().startsWith('not ok'));
    if (code != 0 || failed || passed != planned) {
      throw StateError(
        'KUnit failed (QEMU exit $code, $passed of $planned suites passed)',
      );
    }
    if (planned == 0) throw StateError('No KUnit tests ran');
  } finally {
    work.deleteSync(recursive: true);
    slot.closeSync();
  }
}

/// Picks the QEMU accelerator: hvf, kvm or tcg.
String _accel() {
  final forced = Platform.environment['KUNIT_ACCEL'];
  if (forced != null && forced.isNotEmpty) {
    if (!const ['hvf', 'kvm', 'tcg'].contains(forced)) {
      throw ArgumentError('KUNIT_ACCEL must be hvf, kvm or tcg: $forced');
    }
    return forced;
  }
  if (Platform.isMacOS) return 'hvf';
  if (Platform.isLinux && Abi.current() == Abi.linuxArm64 && _kvmUsable()) {
    return 'kvm';
  }
  return 'tcg';
}

/// True when this user can open /dev/kvm for reading and writing.
bool _kvmUsable() {
  try {
    File('/dev/kvm').openSync(mode: .append).closeSync();
    return true;
  } on FileSystemException {
    return false;
  }
}

/// Downloads the Linux source archive once and checks its SHA-256.
Future<File> _linux(Directory cache) async {
  final file = File('${cache.path}/linux-6.18.60.tar.xz');
  final lock = File('${cache.path}/linux.lock').openSync(mode: .append);
  try {
    lock.lockSync(.blockingExclusive);
    if (!file.existsSync() || !await _hashMatches(file)) {
      final part = File('${file.path}.part');
      final curl = await Process.run('curl', [
        '-fsSL',
        '--retry',
        '2',
        _kLinux,
        '-o',
        part.path,
      ]);
      if (curl.exitCode != 0)
        throw StateError('Download failed: ${curl.stderr}');
      if (!await _hashMatches(part))
        throw StateError('SHA-256 mismatch: $_kLinux');
      part.renameSync(file.path);
    }
    return file;
  } finally {
    lock.closeSync();
  }
}

Future<bool> _hashMatches(File file) async {
  final result = await Process.run('shasum', ['-a', '256', file.path]);
  return result.exitCode == 0 &&
      (result.stdout as String).startsWith('$_kLinuxSha256 ');
}

/// Waits for one of _kSlots build slots. Closing the file frees the slot.
Future<RandomAccessFile> _slot(Directory cache) async {
  var announced = false;
  while (true) {
    final slots =
        int.tryParse(Platform.environment['KUNIT_SLOTS'] ?? '') ?? _kSlots;
    for (var i = 0; i < slots; i++) {
      final file = File('${cache.path}/kunit-slot-$i').openSync(mode: .append);
      try {
        file.lockSync(.exclusive);
        return file;
      } on FileSystemException {
        file.closeSync();
      }
    }
    if (!announced) {
      stderr.writeln('Waiting for a KUnit build slot...');
      announced = true;
    }
    await Future<void>.delayed(const Duration(seconds: 5));
  }
}

/// The builder image tag: a hash of every input of the builder image.
Future<String> _builderTag(Directory bow) async {
  final config = File('${bow.path}/kunit/.kunitconfig').readAsStringSync();
  final key = await _sha256(
    [
      _kBuilderBase,
      _kSnapshot,
      _kBuilderPackages,
      _kLinuxSha256,
      _kPrepare,
      config,
    ].join('\n'),
  );
  return 'tnx-dm-bow-kunit:${key.substring(0, 12)}';
}

/// Builds the builder image once for its inputs. Other runs wait on the
/// same lock. The Linux archive is fetched only when the image is missing.
Future<String> _builder(
  Directory cache,
  Directory bow,
  Future<File> Function() fetchLinux,
) async {
  final config = File('${bow.path}/kunit/.kunitconfig').readAsStringSync();
  final tag = await _builderTag(bow);
  // Check first without the lock: a build of another image must not make
  // runs whose image already exists wait.
  final ready = await Process.run('docker', ['image', 'inspect', tag]);
  if (ready.exitCode == 0) return tag;
  final lock = File('${cache.path}/builder.lock').openSync(mode: .append);
  try {
    lock.lockSync(.blockingExclusive);
    final inspect = await Process.run('docker', ['image', 'inspect', tag]);
    if (inspect.exitCode == 0) return tag;
    stderr.writeln('Building $tag once (about a minute)...');
    final linux = await fetchLinux();
    final context = Directory.systemTemp.createTempSync('tnx-bow-builder-');
    try {
      // A hard link avoids a copy; both are in the user's home volume.
      final ln = Process.runSync('ln', [
        linux.path,
        '${context.path}/linux.tar.xz',
      ]);
      if (ln.exitCode != 0) linux.copySync('${context.path}/linux.tar.xz');
      File('${context.path}/.kunitconfig').writeAsStringSync(config);
      File('${context.path}/prepare.sh').writeAsStringSync(_kPrepare);
      File('${context.path}/Dockerfile').writeAsStringSync('''
FROM $_kBuilderBase
ARG SNAPSHOT=$_kSnapshot
RUN set -eu; test "\$(dpkg --print-architecture)" = arm64; \\
    rm /etc/apt/sources.list.d/debian.sources; \\
    echo "deb [check-valid-until=no] http://snapshot.debian.org/archive/debian/\${SNAPSHOT}/ trixie main" >/etc/apt/sources.list; \\
    apt-get -qq -o Acquire::Retries=3 update; \\
    apt-get -qq -o Acquire::Retries=3 install -y --no-install-recommends \\
    $_kBuilderPackages > /dev/null; \\
    dpkg-query -W -f '\${Package} \${Version} \${Architecture}\\n' | LC_ALL=C sort > /builder-packages.txt; \\
    rm -rf /var/lib/apt/lists/*
COPY . /ctx
RUN LINUX_SHA256=$_kLinuxSha256 sh /ctx/prepare.sh && rm -rf /ctx
''');
      final build = await Process.start('docker', [
        'build',
        '-q',
        '--platform',
        'linux/arm64',
        '-t',
        tag,
        context.path,
      ], mode: .inheritStdio);
      if (await build.exitCode != 0) throw StateError('Cannot build $tag');
    } finally {
      context.deleteSync(recursive: true);
    }
    return tag;
  } finally {
    lock.closeSync();
  }
}

Future<String> _sha256(String text) async {
  final process = await Process.start('shasum', ['-a', '256']);
  process.stdin.write(text);
  await process.stdin.close();
  final out = await process.stdout.transform(utf8.decoder).join();
  await process.stderr.drain<void>();
  if (await process.exitCode != 0) throw StateError('shasum failed');
  return out.split(' ').first;
}
