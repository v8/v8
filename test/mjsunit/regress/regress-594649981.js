// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

function TestResizeBackInBoundsInAlphabetGetter() {
  const rab = new ArrayBuffer(8, {maxByteLength: 16});
  const view = new Uint8Array(rab, 4, 4);
  rab.resize(2);

  let called = false;
  const options = {
    get alphabet() {
      called = true;
      rab.resize(8);
      return 'base64';
    },
  };

  const result = view.setFromBase64('Zm9v', options);
  assertTrue(called);
  assertEquals({read: 4, written: 3}, result);
  assertEquals([102, 111, 111, 0], Array.from(view));
}

function TestResizeBackInBoundsInLastChunkHandlingGetter() {
  const rab = new ArrayBuffer(8, {maxByteLength: 16});
  const view = new Uint8Array(rab, 4, 4);
  rab.resize(2);

  let called = false;
  const options = {
    get lastChunkHandling() {
      called = true;
      rab.resize(8);
      return 'strict';
    },
  };

  const result = view.setFromBase64('Zm9v', options);
  assertTrue(called);
  assertEquals({read: 4, written: 3}, result);
  assertEquals([102, 111, 111, 0], Array.from(view));
}

function TestDetachedReadsOptionsBeforeThrowing() {
  const ab = new ArrayBuffer(8);
  const view = new Uint8Array(ab);
  ab.transfer();

  const log = [];
  const options = {
    get alphabet() {
      log.push('alphabet');
      return 'base64';
    },
    get lastChunkHandling() {
      log.push('lastChunkHandling');
      return 'loose';
    },
  };
  assertThrows(() => view.setFromBase64('Zm9v', options), TypeError);
  assertEquals(['alphabet', 'lastChunkHandling'], log);

  assertThrows(
      () => view.setFromBase64('Zm9v', {
        get alphabet() {
          throw new RangeError('custom');
        },
      }),
      RangeError, 'custom');
}

function TestOutOfBoundsReadsOptionsBeforeThrowing() {
  const rab = new ArrayBuffer(8, {maxByteLength: 16});
  const view = new Uint8Array(rab, 4, 4);
  rab.resize(2);

  const log = [];
  const options = {
    get alphabet() {
      log.push('alphabet');
      return 'base64';
    },
    get lastChunkHandling() {
      log.push('lastChunkHandling');
      return 'loose';
    },
  };
  assertThrows(() => view.setFromBase64('Zm9v', options), TypeError);
  assertEquals(['alphabet', 'lastChunkHandling'], log);
}

function TestSetFromHexChecksStringBeforeDetachedOrOutOfBounds() {
  const ab = new ArrayBuffer(8);
  const detached = new Uint8Array(ab);
  ab.transfer();

  assertThrows(() => detached.setFromHex(123), TypeError, /must be a string/);
  assertThrows(
      () => detached.setFromHex('a'), TypeError, /detached or out-of-bounds/);
  assertThrows(
      () => detached.setFromBase64(123), TypeError, /must be a string/);

  const rab = new ArrayBuffer(8, {maxByteLength: 16});
  const oob = new Uint8Array(rab, 4, 4);
  rab.resize(2);

  assertThrows(() => oob.setFromHex(123), TypeError, /must be a string/);
  assertThrows(
      () => oob.setFromHex('a'), TypeError, /detached or out-of-bounds/);
  assertThrows(() => oob.setFromBase64(123), TypeError, /must be a string/);
}

TestResizeBackInBoundsInAlphabetGetter();
TestResizeBackInBoundsInLastChunkHandlingGetter();
TestDetachedReadsOptionsBeforeThrowing();
TestOutOfBoundsReadsOptionsBeforeThrowing();
TestSetFromHexChecksStringBeforeDetachedOrOutOfBounds();
