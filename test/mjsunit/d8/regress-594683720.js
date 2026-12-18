// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --enable-os-system

if (this.os && os.system) {
  // Create a 512 MiB (2^29 bytes, > String::kMaxLength) sparse file by seeking
  // to the last byte and writing 1 byte. This only allocates a single disk
  // block (~4 KiB), and d8 rejects it upfront via fseek/ftell without reading
  // the file contents, so the test runs in milliseconds.
  const tmpFile = os.system('sh', [
    '-c',
    'f=$(mktemp "${TMPDIR:-/tmp}/v8-large-file.XXXXXX") && ' +
        'dd if=/dev/zero of="$f" bs=1 count=1 seek=536870911 2>/dev/null && ' +
        'printf "%s" "$f"',
  ]);
  try {
    assertThrows(() => d8.file.read(tmpFile), Error, /Input file too large/);
    assertThrows(() => d8.file.execute(tmpFile), Error, /Input file too large/);
  } finally {
    os.system('rm', ['-f', tmpFile]);
  }
}
