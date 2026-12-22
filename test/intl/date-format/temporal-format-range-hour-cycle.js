// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const kRanges = [
  [new Temporal.PlainTime(0, 30), new Temporal.PlainTime(13, 30)],
  [
    new Temporal.PlainDateTime(2026, 1, 1, 0, 30),
    new Temporal.PlainDateTime(2026, 1, 1, 13, 30)
  ],
  [
    Temporal.Instant.from('2026-01-01T00:30Z'),
    Temporal.Instant.from('2026-01-01T13:30Z')
  ],
];

function hours(parts) {
  return parts.filter(({type}) => type === 'hour').map(({value}) => value);
}

function assertHours(expected, locale, options) {
  const formatter =
      new Intl.DateTimeFormat(locale, {...options, timeZone: 'UTC'});
  for (const [start, end] of kRanges) {
    assertEquals(expected, [
      ...hours(formatter.formatToParts(start)),
      ...hours(formatter.formatToParts(end))
    ]);
    assertEquals(expected, hours(formatter.formatRangeToParts(start, end)));
  }
}

const kExpected = {
  'en-US': {
    h11: ['0', '1'],
    h12: ['12', '1'],
    h23: ['00', '13'],
    h24: ['24', '13'],
  },
  'ja': {
    h11: ['0', '1'],
    h12: ['12', '1'],
    h23: ['0', '13'],
    h24: ['24', '13'],
  },
};

for (const hourCycle of ['h11', 'h12', 'h23', 'h24']) {
  for (const locale of ['en-US', 'ja']) {
    const expected = kExpected[locale][hourCycle];
    assertHours(expected, locale, {hourCycle});
    assertHours(expected, `${locale}-u-hc-h11`, {hourCycle});
    assertHours(expected, `${locale}-u-hc-${hourCycle}`, {});
    if (locale !== 'ja' || hourCycle !== 'h12') {
      assertHours(expected, locale, {hourCycle, timeStyle: 'short'});
    }
  }
}
assertHours(kExpected['en-US'].h12, 'en-US', {hour12: true});
assertHours(kExpected['en-US'].h23, 'en-US', {hour12: false});
assertHours(kExpected['ja'].h11, 'ja', {hour12: true});
assertHours(kExpected['ja'].h23, 'ja', {hour12: false});
