#!/usr/bin/env python3
# Copyright 2022 the V8 project authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.

import contextlib
import io
import os
import sys
import unittest

from pathlib import Path
from types import SimpleNamespace

# Needed because the test runner contains relative imports.
TOOLS_PATH = Path(__file__).resolve().parent.parent.parent
sys.path.append(str(TOOLS_PATH))

from testrunner.local import statusfile
from testrunner.local.variants import ALL_VARIANT_FLAGS
from testrunner.local.variants import INCOMPATIBLE_FLAGS_PER_BUILD_VARIABLE
from testrunner.objects.testcase import TestCase
from testrunner.testproc.filter import StatusFileFilterProc
from testrunner.testproc.variant import VariantProc


class TestCaseTest(unittest.TestCase):

  def makeWasmInterpreterFeatureTest(self,
                                     flags,
                                     variant='jitless',
                                     has_interpreter=True):
    suite = FakeSuite()
    suite.test_config = SimpleNamespace(
        extra_flags=[],
        mode_flags=[],
        random_seed=1,
        run_skipped=False,
        verbose=False)
    suite.statusfile = SimpleNamespace(
        variables={'has_wasm_interpreter': has_interpreter})
    test = TestCase(suite, 'feature-test', 'feature-test')
    test._get_source_flags = lambda: flags
    return test.create_subtest(
        VariantProc([variant]),
        0,
        variant=variant,
        flags=ALL_VARIANT_FLAGS[variant])

  def testUnsupportedWasmInterpreterFeatureFlags(self):
    for flag in ('--wasm-js-interop', '--wasm_js_interop', '--wasm-fp16'):
      with self.subTest(flag=flag):
        test = self.makeWasmInterpreterFeatureTest([flag])
        self.assertTrue(test.do_skip)
        self.assertIn('Wasm interpreter', test.skip_reason)

  def testIncompatibleWasmInterpreterFlags(self):
    cases = [
        ('jitless', [], ['--liftoff'], True, [statusfile.FAIL]),
        ('jitless', [], ['--wasm_lazy_compilation'], True, [statusfile.FAIL]),
        ('jitless', [], ['--wasm-code-coverage'], True, [statusfile.FAIL]),
        ('default', ['--wasm-jitless'], ['--wasm-code-coverage'], True,
         [statusfile.FAIL]),
        ('default', [], ['--wasm-code-coverage'], True, [statusfile.PASS]),
        ('default', ['--wasm-jitless'], ['--wasm-code-coverage'], False,
         [statusfile.PASS]),
    ]
    for variant, extra_flags, flags, has_interpreter, outcomes in cases:
      with self.subTest(
          variant=variant, extra_flags=extra_flags, flags=flags,
          has_interpreter=has_interpreter):
        test = self.makeWasmInterpreterFeatureTest(
            flags, variant, has_interpreter=has_interpreter)
        test.test_config.extra_flags = extra_flags
        test.suite.statusfile.variables.update({
            name.lstrip('!'): name.startswith('!')
            for name in INCOMPATIBLE_FLAGS_PER_BUILD_VARIABLE
        })
        self.assertIsNone(test.skip_reason)
        self.assertFalse(test.do_skip)
        self.assertEqual(outcomes, test.expected_outcomes)

  def testWasmInterpreterFeatureFlagsPreserveCompiledRuns(self):
    for variant in ('default', 'stress'):
      for flags in (['--wasm-js-interop'], ['--jitless', '--wasm-js-interop'],
                    ['--liftoff'], ['--wasm_lazy_compilation']):
        with self.subTest(variant=variant, flags=flags):
          test = self.makeWasmInterpreterFeatureTest(flags, variant)
          self.assertFalse(test.do_skip)
          self.assertIsNone(test.skip_reason)

  def testNegatedWasmInterpreterFeatureFlags(self):
    for flag in ('--no-wasm-js-interop', '--nowasm_js_interop'):
      with self.subTest(flag=flag):
        test = self.makeWasmInterpreterFeatureTest([flag])
        self.assertFalse(test.do_skip)
        self.assertIsNone(test.skip_reason)

  def testExplicitWasmInterpreterFlags(self):
    for flag in ('--wasm-jitless', '--wasm_jitless',
                 '--wasm-jitless-if-available-for-testing'):
      with self.subTest(flag=flag):
        test = self.makeWasmInterpreterFeatureTest(['--wasm-js-interop'],
                                                   variant='default')
        test.test_config.extra_flags = [flag]
        self.assertTrue(test.do_skip)

  def testWasmInterpreterFeatureFlagsAfterSeparator(self):
    cases = [
        (['--', '--wasm-js-interop'], False),
        (['--wasm-js-interop', '--', '--no-wasm-js-interop'], True),
    ]
    for flags, skipped in cases:
      with self.subTest(flags=flags):
        test = self.makeWasmInterpreterFeatureTest(flags)
        self.assertEqual(skipped, test.do_skip)

  def testFlagContradictionsAfterSeparator(self):
    # The interpreter filter stops at "--", but the existing contradiction
    # check still considers the arguments after it.
    test = self.makeWasmInterpreterFeatureTest(
        ['--wasm-js-interop', '--', '--no-wasm-js-interop'])
    test.suite.statusfile.variables.update({
        name.lstrip('!'): name.startswith('!')
        for name in INCOMPATIBLE_FLAGS_PER_BUILD_VARIABLE
    })
    self.assertEqual([statusfile.FAIL], test.expected_outcomes)

  def testWasmInterpreterUnavailable(self):
    for flags in (['--wasm-js-interop'],
                  ['--wasm-jitless', '--wasm-js-interop']):
      with self.subTest(flags=flags):
        test = self.makeWasmInterpreterFeatureTest(flags, has_interpreter=False)
        self.assertFalse(test.do_skip)
        self.assertIsNone(test.skip_reason)

  def testWasmInterpreterSkipWithoutStatusFile(self):
    test = self.makeWasmInterpreterFeatureTest(['--wasm-js-interop'])
    test.suite.statusfile = None
    self.assertFalse(test.do_skip)

  def testRunSkippedWasmInterpreterFeatures(self):
    test = self.makeWasmInterpreterFeatureTest(['--wasm-js-interop'])
    test.test_config.run_skipped = True
    self.assertFalse(test.do_skip)

  def testWasmInterpreterSkipReasonIsPrintedInVerboseMode(self):
    for verbose in (False, True):
      with self.subTest(verbose=verbose):
        test = self.makeWasmInterpreterFeatureTest(['--wasm-js-interop'])
        test.test_config.verbose = verbose
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
          self.assertTrue(StatusFileFilterProc(None, None)._filter(test))
        if verbose:
          self.assertIn(test.skip_reason, output.getvalue())
        else:
          self.assertEqual('', output.getvalue())

  def testStatusFileFilterKeepsSupportedWasmInterpreterTests(self):
    test = self.makeWasmInterpreterFeatureTest(['--wasm-exnref'])
    self.assertFalse(StatusFileFilterProc(None, None)._filter(test))

  def testStatusFileSkipWithoutWasmInterpreter(self):
    test = self.makeWasmInterpreterFeatureTest([], has_interpreter=False)
    test._statusfile_outcomes = [statusfile.SKIP]
    self.assertTrue(test.do_skip)
    test.test_config.run_skipped = True
    self.assertFalse(test.do_skip)

  def testSubtestsProperties(self):
    test = TestCase(
        suite=FakeSuite(),
        path='far/away',
        name='parent')
    self.assertEqual(test.rdb_test_id, 'fakeSuite/parent')
    # provide by DuckProcessor
    self.assertEqual(test.processor.name, None)
    self.assertEqual(test.procid, 'fakeSuite/parent')
    self.assertEqual(test.keep_output, False)

    subtest = test.create_subtest(FakeProcessor(), 0, keep_output=True)
    self.assertEqual(subtest.rdb_test_id, 'fakeSuite/parent//fakep/0')
    # provide by FakeProcessor
    self.assertEqual(subtest.processor.name, 'fake_processor1')
    self.assertEqual(subtest.procid, 'fakeSuite/parent.fake_processor1-0')
    self.assertEqual(subtest.keep_output, True)

    subsubtest = subtest.create_subtest(FakeProcessor(), 1)
    self.assertEqual(subsubtest.rdb_test_id,
                     'fakeSuite/parent//fakep/0/fakep/1')
    # provide by FakeProcessor
    self.assertEqual(subsubtest.processor.name, 'fake_processor2')
    self.assertEqual(subsubtest.procid,
                     'fakeSuite/parent.fake_processor1-0.fake_processor2-1')
    self.assertEqual(subsubtest.keep_output, True)


class FakeSuite:

  @property
  def name(self):
    return 'fakeSuite'

  def statusfile_outcomes(self, name, variant):
    return []


class FakeProcessor:
  instance_count = 0

  def __init__(self):
    FakeProcessor.instance_count += 1
    self.idx = FakeProcessor.instance_count

  @property
  def name(self):
    return f'fake_processor{self.idx}'

  def test_suffix(self, test):
    return f'fakep/{test.subtest_id}'


if __name__ == '__main__':
  unittest.main()
