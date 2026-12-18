// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --enable-os-system --streaming-compile

if (this.os && os.system) {
  // Create a 512 MiB (2^29 bytes, > String::kMaxLength) sparse file by writing
  // 2 bytes at offset 0 and seeking to write 1 byte at the end. This only
  // allocates ~8 KiB on disk, and FileSourceStream rejects it upfront via
  // fseek/ftell without streaming or reading the file contents, so the test
  // runs in milliseconds. Start with a single-line comment so that without an
  // upfront size check (e.g. before this fix), the streaming scanner does not
  // stop early with a SyntaxError before hitting the file size limit.
  const tmpFile = os.system('sh', [
    '-c',
    'f=$(mktemp "${TMPDIR:-/tmp}/v8-large-file.XXXXXX") && ' +
        'printf "//" > "$f" && ' +
        'dd if=/dev/zero of="$f" bs=1 count=1 seek=536870911 conv=notrunc ' +
        '2>/dev/null && printf "%s" "$f"',
  ]);
  try {
    assertThrows(() => d8.file.execute(tmpFile), Error, /Input file too large/);
  } finally {
    os.system('rm', ['-f', tmpFile]);
  }
}
