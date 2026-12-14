// SPDX-License-Identifier: Apache-2.0
// Checks whether Android changed the upstream files this fork is based on.
//
// Usage: dart upstream/watch.dart
// Fetches each file in upstream/watch.json from Gitiles (base64 text) and
// compares its SHA-256 with the recorded value. Exits 1 when any differ.
// After reviewing a change, port what is needed, update the copy in
// upstream/ and its row in upstream/README.md, then record the new hash.
import 'dart:convert';
import 'dart:io';

Future<void> main() async {
  final dir = File.fromUri(Platform.script).parent;
  final watch = jsonDecode(
    File('${dir.path}/watch.json').readAsStringSync(),
  ) as Map<String, dynamic>;
  final client = HttpClient();
  var changed = 0;
  try {
    for (final entry in watch['files'] as List<dynamic>) {
      final file = entry as Map<String, dynamic>;
      final name = file['name'] as String;
      final url = file['url'] as String;
      final expected = file['sha256'] as String;
      final request = await client.getUrl(Uri.parse(url));
      final response = await request.close();
      final body = await response.transform(utf8.decoder).join();
      if (response.statusCode != 200) {
        throw HttpException('HTTP ${response.statusCode} for $url');
      }
      final bytes = base64.decode(body.replaceAll(RegExp(r'\s'), ''));
      final actual = await _sha256(bytes);
      if (actual == expected) {
        stdout.writeln('$name: unchanged');
      } else {
        changed++;
        if (Platform.environment['GITHUB_ACTIONS'] == 'true') {
          stdout.writeln('::error title=Upstream changed::$name changed: $url');
        }
        stdout.writeln(
          '$name: CHANGED upstream\n'
          '  recorded $expected\n'
          '  now      $actual\n'
          '  $url',
        );
      }
    }
  } finally {
    client.close();
  }
  if (changed > 0) {
    stdout.writeln(
      'Review the upstream change, port what is needed, then update '
      'upstream/ and upstream/watch.json.',
    );
    exitCode = 1;
  }
}

Future<String> _sha256(List<int> bytes) async {
  final process = await Process.start('shasum', ['-a', '256']);
  process.stdin.add(bytes);
  await process.stdin.close();
  final out = await process.stdout.transform(utf8.decoder).join();
  await process.stderr.drain<void>();
  if (await process.exitCode != 0) throw StateError('shasum failed');
  return out.split(' ').first;
}
