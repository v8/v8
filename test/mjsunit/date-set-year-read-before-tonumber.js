// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// 1970-09-20T12:34:56.789Z: non-Jan-1 in all timezones, non-zero min/sec/ms.
const kMutatedTimestamp = Date.UTC(1970, 8, 20, 12, 34, 56, 789);

function testSetYearValidToMutated(methodName, isUTC, targetYear, expectedYear) {
  const getMonth = isUTC ? "getUTCMonth" : "getMonth";
  const getDate = isUTC ? "getUTCDate" : "getDate";
  const getHours = isUTC ? "getUTCHours" : "getHours";
  const getMinutes = isUTC ? "getUTCMinutes" : "getMinutes";
  const getSeconds = isUTC ? "getUTCSeconds" : "getSeconds";
  const getMilliseconds = isUTC ? "getUTCMilliseconds" : "getMilliseconds";
  const getYear = methodName === "setYear" ? "getYear"
      : (isUTC ? "getUTCFullYear" : "getFullYear");

  for (const mutatedTime of [NaN, kMutatedTimestamp]) {
    const dt = isUTC ? new Date(Date.UTC(1975, 5, 15, 10, 2, 3, 4))
                     : new Date(1975, 5, 15, 10, 2, 3, 4);
    const res = dt[methodName]({
      valueOf() {
        dt.setTime(mutatedTime);
        return targetYear;
      }
    });
    assertEquals(dt.getTime(), res);
    assertFalse(Number.isNaN(res));
    assertEquals(expectedYear, dt[getYear]());
    assertEquals(5, dt[getMonth]());
    assertEquals(15, dt[getDate]());
    assertEquals(10, dt[getHours]());
    assertEquals(2, dt[getMinutes]());
    assertEquals(3, dt[getSeconds]());
    assertEquals(4, dt[getMilliseconds]());
  }
}

function testSetYearInvalidToValid(methodName, isUTC, targetYear, expectedYear) {
  const getMonth = isUTC ? "getUTCMonth" : "getMonth";
  const getDate = isUTC ? "getUTCDate" : "getDate";
  const getHours = isUTC ? "getUTCHours" : "getHours";
  const getMinutes = isUTC ? "getUTCMinutes" : "getMinutes";
  const getSeconds = isUTC ? "getUTCSeconds" : "getSeconds";
  const getMilliseconds = isUTC ? "getUTCMilliseconds" : "getMilliseconds";
  const getYear = methodName === "setYear" ? "getYear"
      : (isUTC ? "getUTCFullYear" : "getFullYear");

  const dt = new Date(NaN);
  const res = dt[methodName]({
    valueOf() {
      dt.setTime(kMutatedTimestamp);
      return targetYear;
    }
  });
  assertEquals(dt.getTime(), res);
  assertEquals(expectedYear, dt[getYear]());
  assertEquals(0, dt[getMonth]());
  assertEquals(1, dt[getDate]());
  assertEquals(0, dt[getHours]());
  assertEquals(0, dt[getMinutes]());
  assertEquals(0, dt[getSeconds]());
  assertEquals(0, dt[getMilliseconds]());

  const dt2 = new Date(NaN);
  const res2 = dt2[methodName]({
    valueOf() {
      dt2.setTime(0);
      return NaN;
    }
  });
  assertTrue(Number.isNaN(res2));
  assertTrue(Number.isNaN(dt2.getTime()));
}

testSetYearValidToMutated("setFullYear", false, 2000, 2000);
testSetYearValidToMutated("setUTCFullYear", true, 2000, 2000);
testSetYearValidToMutated("setYear", false, 99, 99);

testSetYearInvalidToValid("setFullYear", false, 2000, 2000);
testSetYearInvalidToValid("setUTCFullYear", true, 2000, 2000);
testSetYearInvalidToValid("setYear", false, 99, 99);

// Verify month/day ToNumber mutations also do not leak into preserved fields.
for (const [methodName, isUTC] of
         [['setFullYear', false], ['setUTCFullYear', true]]) {
  const getHours = isUTC ? "getUTCHours" : "getHours";
  const getMinutes = isUTC ? "getUTCMinutes" : "getMinutes";
  const getSeconds = isUTC ? "getUTCSeconds" : "getSeconds";
  const getMilliseconds = isUTC ? "getUTCMilliseconds" : "getMilliseconds";
  const getMonth = isUTC ? "getUTCMonth" : "getMonth";
  const getDate = isUTC ? "getUTCDate" : "getDate";

  const dt1 = new Date(0);
  if (isUTC) {
    dt1.setUTCHours(1, 2, 3, 4);
  } else {
    dt1.setHours(1, 2, 3, 4);
  }
  const origDate = dt1[getDate]();
  dt1[methodName](2001, { valueOf() { dt1.setTime(NaN); return 4; } });
  assertEquals(4, dt1[getMonth]());
  assertEquals(origDate, dt1[getDate]());
  assertEquals(1, dt1[getHours]());
  assertEquals(2, dt1[getMinutes]());
  assertEquals(3, dt1[getSeconds]());
  assertEquals(4, dt1[getMilliseconds]());

  const dt2 = new Date(0);
  if (isUTC) {
    dt2.setUTCHours(1, 2, 3, 4);
  } else {
    dt2.setHours(1, 2, 3, 4);
  }
  dt2[methodName](
      2001,
      { valueOf() { dt2.setTime(NaN); return 4; } },
      { valueOf() { dt2.setTime(kMutatedTimestamp); return 15; } });
  assertEquals(4, dt2[getMonth]());
  assertEquals(15, dt2[getDate]());
  assertEquals(1, dt2[getHours]());
  assertEquals(2, dt2[getMinutes]());
  assertEquals(3, dt2[getSeconds]());
  assertEquals(4, dt2[getMilliseconds]());
}
