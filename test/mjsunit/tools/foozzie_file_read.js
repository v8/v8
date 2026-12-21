// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --correctness-fuzzer-suppressions
// Flags: --js-import-bytes
// Files: tools/clusterfuzz/foozzie/v8_mock.js

// Test that d8 file-reading APIs and non-JS filesystem module imports return
// deterministic dummy values under --correctness-fuzzer-suppressions.
// Kept separate from foozzie.js so dynamic import()'s EmptyMessageQueues() call
// does not drain foozzie.js's pending timer/rAF assertions, and to isolate
// --js-import-bytes.

const existing_file = 'test/mjsunit/tools/foozzie_file_read.js';
const missing_file = 'test/mjsunit/tools/does_not_exist.js';
const other_realm = Realm.global(Realm.createAllowCrossRealmAccess());

for (const [global, ab_ctor] of [
  [this, ArrayBuffer],
  [new this.constructor(), ArrayBuffer],
  [other_realm, other_realm.ArrayBuffer],
]) {
  for (const path of [existing_file, missing_file]) {
    assertEquals('', global.d8.file.read(path));
    assertEquals('', global.read(path));
    for (const buf of [
      global.d8.file.read(path, 'binary'),
      global.read(path, 'binary'),
      global.readbuffer(path),
    ]) {
      assertInstanceof(buf, ab_ctor);
      assertEquals(0, buf.byteLength);
    }
    assertFalse(global.d8.file.exists(path));
  }
}

assertEquals('', d8.file.read());
assertEquals('', d8.file.read(existing_file, 'utf8'));

// Argument validation and ToString errors are preserved.
assertThrows(() => d8.file.exists(), Error);
{
  class CustomError extends Error {}
  const throwing = {toString() { throw new CustomError(); }};
  assertThrows(() => d8.file.read(throwing), CustomError);
  assertThrows(() => d8.file.read(existing_file, throwing), CustomError);
  assertThrows(() => readbuffer(throwing), CustomError);
  assertThrows(() => d8.file.exists(throwing), CustomError);
}

// Non-JS filesystem module imports return deterministic empty values for both
// existing and missing files, while data: URLs keep working.
const imported = {};
import('./foozzie_file_read.js', {with: {type: 'text'}}).then(
    m => imported.text = m);
import('./foozzie_file_read.js', {with: {type: 'bytes'}}).then(
    m => imported.bytes = m);
import('../harmony/modules-skip-1.json', {with: {type: 'json'}}).then(
    m => imported.json = m);
import('./foozzie_file_read.js', {with: {type: 'json'}}).then(
    m => imported.invalid_json = m);
import('./does_not_exist.js', {with: {type: 'text'}}).then(
    m => imported.missing_text = m);
import('./does_not_exist.js', {with: {type: 'bytes'}}).then(
    m => imported.missing_bytes = m);
import('./does_not_exist.js', {with: {type: 'json'}}).then(
    m => imported.missing_json = m);
import('data:text/javascript,hello', {with: {type: 'text'}}).then(
    m => imported.data = m);

%PerformMicrotaskCheckpoint();

assertEquals('', imported.text.default);
assertInstanceof(imported.bytes.default, Uint8Array);
assertEquals(0, imported.bytes.default.byteLength);
assertTrue(imported.bytes.default.buffer.immutable);
assertEquals({}, imported.json.default);
assertEquals({}, imported.invalid_json.default);
assertEquals('', imported.missing_text.default);
assertInstanceof(imported.missing_bytes.default, Uint8Array);
assertEquals(0, imported.missing_bytes.default.byteLength);
assertTrue(imported.missing_bytes.default.buffer.immutable);
assertEquals({}, imported.missing_json.default);
assertEquals('hello', imported.data.default);
