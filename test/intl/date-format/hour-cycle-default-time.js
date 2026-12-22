// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const kMidnight = new Date(0);

assertEquals(
    '24:00:00',
    kMidnight.toLocaleTimeString('en', {hourCycle: 'h24', timeZone: 'UTC'}));
assertEquals(
    '0:00:00 AM',
    kMidnight.toLocaleTimeString('en', {hourCycle: 'h11', timeZone: 'UTC'}));

assertEquals(
    '24:00:00',
    new Intl
        .DateTimeFormat('en', {
          hour: 'numeric',
          minute: 'numeric',
          second: 'numeric',
          hourCycle: 'h24',
          timeZone: 'UTC'
        })
        .format(kMidnight));
