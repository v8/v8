// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --js-defer-import-eval --bundle

// When a top-level-await module in a cycle rejects, the rejection only
// reaches its [[AsyncParentModules]], up to the cycle root. Another
// top-level-await module of the same cycle that is still awaiting stays
// kEvaluatingAsync, but its strongly connected component is already
// evaluated, as its cycle root has an [[EvaluationError]]. So
// ReadyForSyncExecution is true for it, and accessing its deferred namespace
// rethrows the cycle's error instead of throwing a TypeError.
// https://tc39.es/proposal-defer-import-eval/#sec-ReadyForSyncExecution

// JS_BUNDLE_MODULE:setup.mjs
export const error = new Error('failing failed');
export const unblock = Promise.withResolvers();
export const finished = Promise.withResolvers();

// JS_BUNDLE_MODULE:root.mjs
import './failing.mjs';
import './pending.mjs';

// JS_BUNDLE_MODULE:failing.mjs
import {error} from 'setup.mjs';
import './root.mjs';
await 0;
throw error;

// JS_BUNDLE_MODULE:pending.mjs
import {unblock, finished} from 'setup.mjs';
import './root.mjs';
export let x = 42;
await unblock.promise;
finished.resolve();

// JS_BUNDLE_MODULE:wrapper.mjs
import './pending.mjs';
export let y = 17;

// JS_BUNDLE_MODULE:deferred.mjs
import defer * as ns from './pending.mjs';
import defer * as wrapper_ns from './wrapper.mjs';
export {ns, wrapper_ns};

// JS_BUNDLE_MODULE_ENTRYPOINT
import {error, unblock, finished} from 'setup.mjs';

let rejected = false;
await import('./root.mjs').catch(e => {
  assertSame(error, e);
  rejected = true;
});
assertTrue(rejected);

// pending.mjs is still awaiting, while its cycle root has failed.
// A wrapper that imports it is checked through the worklist instead.
const {ns, wrapper_ns} = await import('./deferred.mjs');
assertThrowsEquals(() => ns.x, error);
assertThrowsEquals(() => Reflect.ownKeys(ns), error);
assertThrowsEquals(() => wrapper_ns.y, error);
assertThrowsEquals(() => Reflect.ownKeys(wrapper_ns), error);

// Once pending.mjs finishes, its cycle has still failed.
unblock.resolve();
await finished.promise;
// Let AsyncModuleExecutionFulfilled transition pending.mjs to kEvaluated.
await 0;
assertThrowsEquals(() => ns.x, error);
assertThrowsEquals(() => Reflect.ownKeys(ns), error);
