// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

function assertSameLocaleFields(a, b) {
  assertEquals(a.language, b.language);
  assertEquals(a.script, b.script);
  assertEquals(a.region, b.region);
  assertEquals(a.variants, b.variants);
  assertEquals(a.baseName, b.baseName);
  assertEquals(a.calendar, b.calendar);
  assertEquals(a.collation, b.collation);
  assertEquals(a.firstDayOfWeek, b.firstDayOfWeek);
  assertEquals(a.hourCycle, b.hourCycle);
  assertEquals(a.caseFirst, b.caseFirst);
  assertEquals(a.numeric, b.numeric);
  assertEquals(a.numberingSystem, b.numberingSystem);
  assertEquals(a.toString(), b.toString());
}

const invalidTags = [
  '',
  'invalid_tag',
  'abcdefghi',
  'en-US\0',
  'en-US\0foo',
  'en-\u00e9',
  'en-\u0155S',
  'en-US-a-b',
];

// 1. Repeated construction returns distinct objects with identical fields.
{
  const a = new Intl.Locale('en-US');
  const b = new Intl.Locale('en-US');
  const c = new Intl.Locale('en-US', undefined);
  assertFalse(a === b);
  assertFalse(a === c);
  assertFalse(b === c);
  a.customProp = 42;
  assertEquals(undefined, b.customProp);
  assertSameLocaleFields(a, b);
  assertSameLocaleFields(a, c);
  assertEquals('en-US', a.baseName);
  assertEquals('en-US', b.baseName);
  assertEquals('en-US', c.baseName);

  // Calling all Intl.Locale methods must not mutate any shared icu::Locale.
  assertEquals('en-Latn-US', a.maximize().toString());
  assertEquals('en', a.minimize().toString());
  assertTrue(Array.isArray(a.getCalendars()));
  assertTrue(Array.isArray(a.getCollations()));
  assertTrue(Array.isArray(a.getHourCycles()));
  assertTrue(Array.isArray(a.getNumberingSystems()));
  assertEquals('ltr', a.getTextInfo().direction);
  assertTrue(Array.isArray(a.getTimeZones()));
  assertEquals('object', typeof a.getWeekInfo());

  const d = new Intl.Locale('en-US');
  assertSameLocaleFields(a, d);
  assertEquals('en-US', d.baseName);
}

// 2. Empty ICU baseName ('und') works across repeated lookups and extensions.
{
  const u1 = new Intl.Locale('und');
  assertEquals('und', u1.baseName);
  assertEquals('und', u1.language);
  const u2 = new Intl.Locale('und');
  assertFalse(u1 === u2);
  assertEquals('und', u2.baseName);
  assertEquals('und', u2.language);
  assertSameLocaleFields(u1, u2);
  const uExt = new Intl.Locale('und-u-ca-gregory');
  assertEquals('und', uExt.baseName);
  assertEquals('gregory', uExt.calendar);
  assertEquals('und', u1.baseName);
}

// 3. Non-canonical tags, extensions, variants, and long (> SSO) baseNames.
{
  const tags = [
    ['EN-us', 'en-US', 'en-US'],
    [
      'cmn-Hans-CN-u-ca-chinese-hc-h23-kf-upper-kn-true-nu-hanidec',
      'zh-Hans-CN',
      'zh-Hans-CN-u-ca-chinese-hc-h23-kf-upper-kn-nu-hanidec',
    ],
    ['sr-Latn-RS-revised', 'sr-Latn-RS-revised', 'sr-Latn-RS-revised'],
    [
      'en-Latn-US-1901-1994-1996-alalc97-baku1926',
      'en-Latn-US-1901-1994-1996-alalc97-baku1926',
      'en-Latn-US-1901-1994-1996-alalc97-baku1926',
    ],
    ['en-US-u-ca-gregory', 'en-US', 'en-US-u-ca-gregory'],
    ['en-US-u-nu-latn', 'en-US', 'en-US-u-nu-latn'],
  ];
  for (const [tag, expectedBaseName, expectedStr] of tags) {
    const first = new Intl.Locale(tag);
    const second = new Intl.Locale(tag);
    assertFalse(first === second);
    assertEquals(expectedBaseName, first.baseName);
    assertEquals(expectedBaseName, second.baseName);
    assertEquals(expectedStr, first.toString());
    assertEquals(expectedStr, second.toString());
    assertSameLocaleFields(first, second);
  }
}

// 4. Different string representations (TwoByte, SlicedString, ConsString).
{
  // Use a >= 13-char tag constructed at runtime so SlicedString and ConsString
  // exceed kMinLength (13) and are genuinely exercised in String::IsEqualTo.
  const longTag = 'en-US-u-ca-gregory';
  const warmed = new Intl.Locale(longTag);
  const concat = (a, b) => a + b;
  const twoByteSliced = concat('\u2603', longTag).slice(1);
  const oneByteSliced = concat('x', longTag).slice(1);
  const cons = concat('en-US-u-ca-', 'gregory');
  const fromTwoByteSliced = new Intl.Locale(twoByteSliced);
  const fromOneByteSliced = new Intl.Locale(oneByteSliced);
  const fromCons = new Intl.Locale(cons);
  assertSameLocaleFields(warmed, fromTwoByteSliced);
  assertSameLocaleFields(warmed, fromOneByteSliced);
  assertSameLocaleFields(warmed, fromCons);

  // Also verify flat TwoByte short tags.
  const shortWarmed = new Intl.Locale('en-US');
  const flatTwoByte = concat('\u2603', 'en-US').slice(1);
  assertSameLocaleFields(shortWarmed, new Intl.Locale(flatTwoByte));
}

// 5. Subclassing preserves derived map / prototype across repeated calls.
{
  class MyLocale extends Intl.Locale {
    constructor(tag, options) {
      super(tag, options);
      this.tagCopy = tag;
    }
  }
  const s1 = new MyLocale('de-DE');
  const s2 = new MyLocale('de-DE');
  assertFalse(s1 === s2);
  assertTrue(s1 instanceof MyLocale);
  assertTrue(s2 instanceof MyLocale);
  assertTrue(s1 instanceof Intl.Locale);
  assertEquals(MyLocale.prototype, Object.getPrototypeOf(s1));
  assertEquals(MyLocale.prototype, Object.getPrototypeOf(s2));
  assertEquals('de-DE', s1.baseName);
  assertEquals('de-DE', s2.baseName);
  assertEquals('de-DE', s2.tagCopy);

  // Side effects in newTarget.prototype lookup must not confuse the cache.
  const base = new Intl.Locale('en-US');
  assertEquals('en-US', base.baseName);
  let protoReads = 0;
  function Dummy() {}
  const proxyTarget = new Proxy(Dummy, {
    get(target, prop, receiver) {
      if (prop === 'prototype') {
        protoReads++;
        assertEquals('fr-FR', new Intl.Locale('fr-FR').baseName);
        return MyLocale.prototype;
      }
      return Reflect.get(target, prop, receiver);
    },
  });
  const constructed = Reflect.construct(Intl.Locale, ['en-US'], proxyTarget);
  assertEquals(1, protoReads);
  assertTrue(constructed instanceof MyLocale);
  assertEquals('en-US', constructed.baseName);
}

// 6. Invalid tags throw and leave subsequent valid lookups intact.
{
  const four = ['en-US', 'en', 'de-DE', 'fr-FR'];
  const warmed = four.map((t) => new Intl.Locale(t));
  for (let i = 0; i < four.length; i++) {
    assertEquals(four[i], warmed[i].baseName);
  }
  for (const bad of invalidTags) {
    assertThrows(() => new Intl.Locale(bad), RangeError);
    assertThrows(() => new Intl.Locale(bad, undefined), RangeError);
  }
  for (let i = 0; i < four.length; i++) {
    const loc = new Intl.Locale(four[i]);
    assertFalse(loc === warmed[i]);
    assertEquals(four[i], loc.baseName);
    assertSameLocaleFields(warmed[i], loc);
  }
}

// 7. Observable options/tag side effects are never skipped.
{
  assertEquals('en-US', new Intl.Locale('en-US').baseName);

  // Options object getters must still be invoked.
  let getterCalls = [];
  const opts = {
    get language() {
      getterCalls.push('language');
      return undefined;
    },
    get region() {
      getterCalls.push('region');
      return 'GB';
    },
    get calendar() {
      getterCalls.push('calendar');
      return 'gregory';
    },
  };
  const withOpts = new Intl.Locale('en-US', opts);
  assertEquals(['language', 'region', 'calendar'], getterCalls);
  assertEquals('en-GB', withOpts.baseName);
  assertEquals('gregory', withOpts.calendar);

  // Options override must not pollute the cached tag-only entry.
  const plain = new Intl.Locale('en-US');
  assertEquals('en-US', plain.baseName);
  assertEquals(undefined, plain.calendar);

  // null options must still throw TypeError.
  assertThrows(() => new Intl.Locale('en-US', null), TypeError);

  // Non-string tag toString() must still be invoked every time (including
  // propagating errors and respecting side effects before caching).
  let toStringCalls = 0;
  const tagObj = {
    toString() {
      toStringCalls++;
      // Warm a different tag during toString() to verify lookup uses the
      // returned string.
      assertEquals('de-DE', new Intl.Locale('de-DE').baseName);
      return 'en-US';
    },
  };
  assertEquals('en-US', new Intl.Locale(tagObj).baseName);
  assertEquals('en-US', new Intl.Locale(tagObj).baseName);
  assertEquals(2, toStringCalls);

  const throwingTag = {
    toString() {
      throw new URIError('boom');
    },
  };
  assertThrows(() => new Intl.Locale(throwingTag), URIError);

  // String wrapper objects must still invoke toString() before caching.
  let wrapperToStringCalls = 0;
  const strObj = new String('en-US');
  strObj.toString = () => {
    wrapperToStringCalls++;
    return 'fr-FR';
  };
  assertEquals('fr-FR', new Intl.Locale(strObj).baseName);
  assertEquals(1, wrapperToStringCalls);

  // Primitive non-undefined options must still coerce via ToObject.
  let numProtoCalendarReads = 0;
  Object.defineProperty(Number.prototype, 'calendar', {
    configurable: true,
    get() {
      numProtoCalendarReads++;
      return 'hebrew';
    },
  });
  try {
    const primOpts = new Intl.Locale('en-US', 5);
    assertEquals(1, numProtoCalendarReads);
    assertEquals('hebrew', primOpts.calendar);
  } finally {
    delete Number.prototype.calendar;
  }

  // Passing an existing Intl.Locale object works identically across repeated
  // cache lookups.
  const copy1 = new Intl.Locale(withOpts);
  const copy2 = new Intl.Locale(withOpts);
  assertFalse(withOpts === copy1);
  assertFalse(copy1 === copy2);
  assertSameLocaleFields(withOpts, copy1);
  assertSameLocaleFields(withOpts, copy2);

  // Object.prototype getters must be invoked for `{}` but NOT for undefined.
  let protoCalendarReads = 0;
  Object.defineProperty(Object.prototype, 'calendar', {
    configurable: true,
    get() {
      protoCalendarReads++;
      return 'buddhist';
    },
  });
  try {
    const noOpts = new Intl.Locale('en-US');
    const undefOpts = new Intl.Locale('en-US', undefined);
    assertEquals(0, protoCalendarReads);
    assertEquals(undefined, noOpts.calendar);
    assertEquals(undefined, undefOpts.calendar);

    const emptyOpts = new Intl.Locale('en-US', {});
    assertEquals(1, protoCalendarReads);
    assertEquals('buddhist', emptyOpts.calendar);
  } finally {
    delete Object.prototype.calendar;
  }
}

// 8. Overly long tags (> 128 chars) work and leave normal lookups intact.
{
  assertEquals('en-US', new Intl.Locale('en-US').baseName);
  const longPriv = 'en-US-x' +
      '-a123456'.repeat(20);
  assertTrue(longPriv.length > 128);
  const l1 = new Intl.Locale(longPriv);
  const l2 = new Intl.Locale(longPriv);
  assertFalse(l1 === l2);
  assertEquals('en-US', l1.baseName);
  assertEquals(longPriv, l1.toString());
  assertSameLocaleFields(l1, l2);
  assertEquals('en-US', new Intl.Locale('en-US').baseName);
}

// 9. Alternating 2-4 locales (exercising all MRU slots and promotions).
{
  const fourTags = ['en-US', 'en', 'de-DE', 'fr-FR'];
  const refs = fourTags.map((t) => new Intl.Locale(t));
  for (let i = 0; i < fourTags.length; i++) {
    assertEquals(fourTags[i], refs[i].baseName);
  }

  // Strict 2-locale alternation (en-US / en).
  for (let i = 0; i < 10; i++) {
    for (let idx = 0; idx < 2; idx++) {
      const loc = new Intl.Locale(fourTags[idx]);
      assertFalse(loc === refs[idx]);
      assertEquals(fourTags[idx], loc.baseName);
      assertSameLocaleFields(refs[idx], loc);
    }
  }

  // Forward, reverse, and interleaved orders across all 4 slots.
  const accessOrder = [0, 1, 2, 3, 0, 2, 1, 3, 3, 2, 1, 0, 1, 0, 3, 2];
  for (const idx of accessOrder) {
    const loc = new Intl.Locale(fourTags[idx]);
    assertFalse(loc === refs[idx]);
    assertEquals(fourTags[idx], loc.baseName);
    assertSameLocaleFields(refs[idx], loc);
  }
  for (let round = 0; round < 3; round++) {
    for (const idx of accessOrder) {
      assertEquals(fourTags[idx], refs[idx].baseName);
    }
  }

  // Empty ICU baseName ('und') alternating inside a 4-locale working set.
  const undGroup = ['und', 'en-US', 'en', 'de-DE'];
  const undRefs = undGroup.map((t) => new Intl.Locale(t));
  for (const idx of [0, 1, 2, 3, 0, 3, 0, 2, 0, 1, 0]) {
    const loc = new Intl.Locale(undGroup[idx]);
    assertEquals(undGroup[idx], loc.baseName);
    assertSameLocaleFields(undRefs[idx], loc);
  }
}

// 10. Rotating through >4 locales (exercising MRU eviction and re-insertion).
{
  const six = ['en-US', 'en', 'de-DE', 'fr-FR', 'ja-JP', 'es-ES'];
  const refs = new Map(six.map((tag) => [tag, new Intl.Locale(tag)]));
  for (let round = 0; round < 3; round++) {
    for (const tag of six) {
      const loc = new Intl.Locale(tag);
      assertFalse(loc === refs.get(tag));
      assertEquals(tag, loc.baseName);
      assertSameLocaleFields(refs.get(tag), loc);
    }
  }
}
