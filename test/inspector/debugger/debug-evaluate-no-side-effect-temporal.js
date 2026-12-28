// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const {contextGroup, Protocol} =
    InspectorTest.start('Tests side-effect-free Temporal builtins.');

contextGroup.addScript(`
var sideEffects = 0;
void Temporal;
void Date.prototype.toTemporalInstant;

var pd = new Temporal.PlainDate(2024, 6, 15);
var pt = new Temporal.PlainTime(12, 30, 45, 100, 200, 300);
var pdt = new Temporal.PlainDateTime(2024, 6, 15, 12, 30, 45);
var zdt = new Temporal.ZonedDateTime(1700000000000000000n, 'UTC');
var dur = new Temporal.Duration(1, 2, 3, 4, 5, 6, 7, 8, 9, 10);
var inst = new Temporal.Instant(1700000000000000000n);
var pym = new Temporal.PlainYearMonth(2024, 6);
var pmd = new Temporal.PlainMonthDay(6, 15);
var dt = new Date(1700000000000);
var nanDt = new Date(NaN);

var snapshots = [
  pd.toString(), pt.toString(), pdt.toString(), zdt.toString(),
  dur.toString(), inst.toString(), pym.toString(), pmd.toString(),
  dt.getTime(),
];
`);

async function evalSE(expression) {
  const {result} = await Protocol.Runtime.evaluate({
    expression,
    throwOnSideEffect: true,
    returnByValue: true,
  });
  return result;
}

InspectorTest.runAsyncTestSuite([
  async function testAllPureTemporal() {
    const exprs = [
      // Now
      'Temporal.Now.instant()',
      'Temporal.Now.timeZoneId()',
      'Temporal.Now.plainDateTimeISO()',
      'Temporal.Now.zonedDateTimeISO()',
      'Temporal.Now.plainDateISO()',
      'Temporal.Now.plainTimeISO()',
      // PlainDate
      'new Temporal.PlainDate(2024, 6, 15)',
      'Temporal.PlainDate.from("2024-06-15")',
      'Temporal.PlainDate.compare(pd, "2024-06-16")',
      'pd.calendarId', 'pd.era', 'pd.eraYear', 'pd.year', 'pd.month',
      'pd.monthCode', 'pd.day', 'pd.dayOfWeek', 'pd.dayOfYear',
      'pd.weekOfYear', 'pd.yearOfWeek', 'pd.daysInWeek', 'pd.daysInMonth',
      'pd.daysInYear', 'pd.monthsInYear', 'pd.inLeapYear',
      'pd.toPlainYearMonth()', 'pd.toPlainMonthDay()',
      'pd.add({days: 1})', 'pd.subtract({days: 1})',
      'pd.with({day: 1})', 'pd.withCalendar("gregory")',
      'pd.until("2024-07-01")', 'pd.since("2024-06-01")',
      'pd.equals("2024-06-15")', 'pd.toPlainDateTime(pt)',
      'pd.toZonedDateTime("UTC")', 'pd.toString()',
      'pd.toLocaleString("en-US")', 'pd.toJSON()',
      // PlainTime
      'new Temporal.PlainTime(1, 2, 3, 4, 5, 6)',
      'Temporal.PlainTime.from("12:30:45")',
      'Temporal.PlainTime.compare(pt, "12:00:00")',
      'pt.hour', 'pt.minute', 'pt.second', 'pt.millisecond', 'pt.microsecond',
      'pt.nanosecond', 'pt.add({hours: 1})', 'pt.subtract({hours: 1})',
      'pt.with({hour: 1})', 'pt.until("13:00:00")', 'pt.since("12:00:00")',
      'pt.round("minute")', 'pt.equals("12:30:45.1002003")', 'pt.toString()',
      'pt.toLocaleString("en-US")', 'pt.toJSON()',
      // PlainDateTime
      'new Temporal.PlainDateTime(2024, 6, 15, 1, 2, 3)',
      'Temporal.PlainDateTime.from("2024-06-15T12:30:45")',
      'Temporal.PlainDateTime.compare(pdt, "2024-06-15T12:00:00")',
      'pdt.calendarId', 'pdt.era', 'pdt.eraYear', 'pdt.year', 'pdt.month',
      'pdt.monthCode', 'pdt.day', 'pdt.hour', 'pdt.minute', 'pdt.second',
      'pdt.millisecond', 'pdt.microsecond', 'pdt.nanosecond', 'pdt.dayOfWeek',
      'pdt.dayOfYear', 'pdt.weekOfYear', 'pdt.yearOfWeek', 'pdt.daysInWeek',
      'pdt.daysInMonth', 'pdt.daysInYear', 'pdt.monthsInYear', 'pdt.inLeapYear',
      'pdt.with({day: 1})', 'pdt.withPlainTime(pt)',
      'pdt.withCalendar("gregory")', 'pdt.add({days: 1})',
      'pdt.subtract({days: 1})', 'pdt.until(pdt)', 'pdt.since(pdt)',
      'pdt.round("hour")', 'pdt.equals(pdt)', 'pdt.toString()', 'pdt.toJSON()',
      'pdt.toLocaleString("en-US")', 'pdt.toZonedDateTime("UTC")',
      'pdt.toPlainDate()', 'pdt.toPlainTime()',
      // ZonedDateTime
      'new Temporal.ZonedDateTime(0n, "UTC")',
      'Temporal.ZonedDateTime.from("2024-06-15T12:00:00[UTC]")',
      'Temporal.ZonedDateTime.compare(zdt, zdt)',
      'zdt.timeZoneId', 'zdt.calendarId', 'zdt.era', 'zdt.eraYear', 'zdt.year',
      'zdt.month', 'zdt.monthCode', 'zdt.day', 'zdt.hour', 'zdt.minute',
      'zdt.second', 'zdt.millisecond', 'zdt.microsecond', 'zdt.nanosecond',
      'zdt.epochMilliseconds', 'zdt.epochNanoseconds', 'zdt.dayOfWeek',
      'zdt.dayOfYear', 'zdt.weekOfYear', 'zdt.yearOfWeek', 'zdt.hoursInDay',
      'zdt.daysInWeek', 'zdt.daysInMonth', 'zdt.daysInYear', 'zdt.monthsInYear',
      'zdt.inLeapYear', 'zdt.offsetNanoseconds', 'zdt.offset',
      'zdt.with({day: 1})', 'zdt.withPlainTime(pt)',
      'zdt.withTimeZone("America/New_York")', 'zdt.withCalendar("gregory")',
      'zdt.add({hours: 1})', 'zdt.subtract({hours: 1})', 'zdt.until(zdt)',
      'zdt.since(zdt)', 'zdt.round("hour")', 'zdt.equals(zdt)',
      'zdt.toString()', 'zdt.toJSON()', 'zdt.toLocaleString("en-US")',
      'zdt.startOfDay()', 'zdt.getTimeZoneTransition("next")',
      'zdt.toInstant()', 'zdt.toPlainDate()', 'zdt.toPlainTime()',
      'zdt.toPlainDateTime()',
      // Duration
      'new Temporal.Duration(1, 2, 3, 4)',
      'Temporal.Duration.from("P1DT2H")',
      'Temporal.Duration.compare(dur, dur, {relativeTo: pd})',
      'dur.years', 'dur.months', 'dur.weeks', 'dur.days', 'dur.hours',
      'dur.minutes', 'dur.seconds', 'dur.milliseconds', 'dur.microseconds',
      'dur.nanoseconds', 'dur.sign', 'dur.blank', 'dur.with({days: 1})',
      'dur.negated()', 'dur.abs()',
      'Temporal.Duration.from({hours: 1}).add({minutes: 30})',
      'Temporal.Duration.from({hours: 1}).subtract({minutes: 30})',
      'dur.round({smallestUnit: "day", relativeTo: pd})',
      'dur.total({unit: "day", relativeTo: pd})', 'dur.toString()',
      'dur.toJSON()', 'dur.toLocaleString("en-US")',
      // Instant
      'new Temporal.Instant(0n)',
      'Temporal.Instant.from("2024-06-15T00:00:00Z")',
      'Temporal.Instant.fromEpochMilliseconds(0)',
      'Temporal.Instant.fromEpochNanoseconds(0n)',
      'Temporal.Instant.compare(inst, inst)', 'inst.epochMilliseconds',
      'inst.epochNanoseconds', 'inst.add({seconds: 10})',
      'inst.subtract({seconds: 10})', 'inst.until(inst)', 'inst.since(inst)',
      'inst.round("second")', 'inst.equals(inst)', 'inst.toString()',
      'inst.toJSON()', 'inst.toLocaleString("en-US")',
      'inst.toZonedDateTimeISO("UTC")',
      // PlainYearMonth
      'new Temporal.PlainYearMonth(2024, 6)',
      'Temporal.PlainYearMonth.from("2024-06")',
      'Temporal.PlainYearMonth.compare(pym, pym)', 'pym.calendarId', 'pym.era',
      'pym.eraYear', 'pym.year', 'pym.month', 'pym.monthCode', 'pym.daysInYear',
      'pym.daysInMonth', 'pym.monthsInYear', 'pym.inLeapYear',
      'pym.with({month: 7})', 'pym.add({months: 1})',
      'pym.subtract({months: 1})', 'pym.until(pym)', 'pym.since(pym)',
      'pym.equals(pym)', 'pym.toString()', 'pym.toJSON()',
      'pym.toLocaleString("en-US-u-ca-iso8601")', 'pym.toPlainDate({day: 1})',
      // PlainMonthDay
      'new Temporal.PlainMonthDay(6, 15)',
      'Temporal.PlainMonthDay.from("06-15")', 'pmd.calendarId', 'pmd.monthCode',
      'pmd.day', 'pmd.with({day: 1})', 'pmd.equals(pmd)', 'pmd.toString()',
      'pmd.toJSON()', 'pmd.toLocaleString("en-US-u-ca-iso8601")',
      'pmd.toPlainDate({year: 2024})',
      // Date.prototype.toTemporalInstant
      'dt.toTemporalInstant()',
    ];
    let ok = 0;
    for (const e of exprs) {
      const r = await evalSE('void (' + e + ')');
      if (r.exceptionDetails) {
        InspectorTest.log('FAIL ' + e + ': ' + r.result.className);
      } else {
        ok++;
      }
    }
    InspectorTest.log('pure: ' + ok + '/' + exprs.length);
  },

  async function testValueOfAndSideEffects() {
    let typeErrors = 0;
    for (const name of ['pd', 'pt', 'pdt', 'zdt', 'dur', 'inst', 'pym', 'pmd']) {
      const r = await evalSE(name + '.valueOf()');
      if (r.exceptionDetails && r.result.className === 'TypeError') {
        typeErrors++;
      } else {
        InspectorTest.log('UNEXPECTED valueOf ' + name);
      }
    }
    InspectorTest.log('valueOf TypeErrors: ' + typeErrors + '/8');

    const nanR = await evalSE('nanDt.toTemporalInstant()');
    InspectorTest.log('nanDt: THREW ' + nanR.result.className);

    const tcR = await evalSE(
        'try { Temporal.PlainDate.from({get year() { sideEffects++; return 2024; }, month: 1, day: 1}); } catch (e) { sideEffects += 100; }');
    InspectorTest.log('getter in try/catch: THREW ' + tcR.result.className);

    const stpR = await evalSE(
        'Temporal.PlainDate.from({year: {[Symbol.toPrimitive]: function() { sideEffects++; return 2024; }}, month: 1, day: 1})');
    InspectorTest.log('toPrimitive: THREW ' + stpR.result.className);

    const locR = await evalSE(
        'pd.toLocaleString("en-US", {get dateStyle() { sideEffects++; return "short"; }})');
    InspectorTest.log('toLocaleString getter: THREW ' + locR.result.className);

    const checkUnmodified = await evalSE(`
      pd.toString() === snapshots[0] &&
      pt.toString() === snapshots[1] &&
      pdt.toString() === snapshots[2] &&
      zdt.toString() === snapshots[3] &&
      dur.toString() === snapshots[4] &&
      inst.toString() === snapshots[5] &&
      pym.toString() === snapshots[6] &&
      pmd.toString() === snapshots[7] &&
      dt.getTime() === snapshots[8] &&
      sideEffects === 0
    `);
    InspectorTest.log('unmodified: ' + checkUnmodified.result.value);
  },
]);
