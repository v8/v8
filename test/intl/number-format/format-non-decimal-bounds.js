// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const nf = new Intl.NumberFormat("en");
const infinityStr = nf.format(Infinity);
const negInfinityStr = nf.format(-Infinity);
const nanStr = nf.format(NaN);

// Midpoint between Number.MAX_VALUE and 2**1024: (2**1024 - 2**970).
const barelyTooBig = (2n ** 1024n) - (2n ** 970n);
const almostTooBig = barelyTooBig - 1n;

assertFalse(infinityStr === nf.format(barelyTooBig));
assertFalse(negInfinityStr === nf.format(-barelyTooBig));

const bases = [
  ["0x", 16],
  ["0X", 16],
  ["0b", 2],
  ["0B", 2],
  ["0o", 8],
  ["0O", 8],
];

for (const [prefix, radix] of bases) {
  const over = prefix + barelyTooBig.toString(radix);
  const under = prefix + almostTooBig.toString(radix);
  const overPadded = "  " + prefix + "0000" + barelyTooBig.toString(radix) + "  ";

  assertEquals(infinityStr, nf.format(over));
  assertEquals(infinityStr, nf.format(overPadded));
  assertEquals(nf.format(almostTooBig), nf.format(under));

  const overParts = nf.formatToParts(over);
  assertEquals(1, overParts.length);
  assertEquals("infinity", overParts[0].type);

  const rangeStr = nf.formatRange(0, over);
  assertTrue(rangeStr.includes(infinityStr));
  const rangeParts = nf.formatRangeToParts(0, over);
  assertTrue(rangeParts.some((p) => p.type === "infinity"));
}

// Huge valid and invalid non-decimal strings should not hit ICU digit limits.
assertEquals(infinityStr, nf.format("0x" + "f".repeat(1000000)));
assertEquals(nanStr, nf.format("0x" + "f".repeat(1000) + "z"));
