// Copyright 2025 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --expose-externalize-string

// See FindWorthwhileInterval and the frequency_collator.
const encourage_boyer_moore = "abcdefghijklmnopqrstuvwxyz";

// Unfortunately there's currently no way to verify that we've generated a
// certain bytecode.
// TODO(jgruber): Add one if needed again in the future.

{
  const r = /<script|<style|<link/i;
  r.exec(encourage_boyer_moore);
  assertEquals(0, r.exec("<sTyle").index);
  assertEquals(4, r.exec("....<sTyle").index);
  assertEquals(16, r.exec("................<sTyle").index);
}

{
  const r = /aaabbb|aaaccc|aaddddd/i;
  r.exec(encourage_boyer_moore);
  assertEquals(0, r.exec("aaddddd").index);
  assertEquals(4, r.exec("....aaddddd").index);
  assertEquals(16, r.exec("................aaddddd").index);
}

{
  const r = /aaaabbb|aaaaccc|aaaddddd/i;
  r.exec(encourage_boyer_moore);
  {
    const s = "aaaabbb";
    assertEquals(0, r.exec("" + s).index);
    assertEquals(4, r.exec("...." + s).index);
    assertEquals(16, r.exec("................" + s).index);
  }
  {
    const s = "aaaaccc";
    assertEquals(0, r.exec("" + s).index);
    assertEquals(4, r.exec("...." + s).index);
    assertEquals(16, r.exec("................" + s).index);
  }
  {
    const s = "aaaddddd";
    assertEquals(0, r.exec("" + s).index);
    assertEquals(4, r.exec("...." + s).index);
    assertEquals(16, r.exec("................" + s).index);
  }
}

{
  // TODO(jgruber): Interesting pattern:
  // * A slightly different form causes us to miss the peephole opt.
  // * Inefficient single-char tail comparisons.
  const r = /aaabbbbbbbb|aaacccccccc|aadddddddd/i;
  r.exec(encourage_boyer_moore);
  const s = "aaabbbbbbbb";
  assertEquals(0, r.exec("" + s).index);
  assertEquals(4, r.exec("...." + s).index);
  assertEquals(16, r.exec("................" + s).index);
}

// Comprehensive boundary, case, non-ASCII, and external-string checks for
// single-position SIMD prefiltering in SkipUntilOneOfMasked3.
{
  function makeExternal(s) {
    const ext = createExternalizableString(s);
    try {
      externalizeString(ext);
    } catch (e) {
      // Short strings cannot be externalized in-place on some configurations
      // (e.g. pointer compression without sandbox).
      assertTrue(s.length < 16);
    }
    return ext;
  }

  // Compile on empty string (0 sampled frequencies; previously selected a wide
  // multi-position Boyer-Moore union table). Use a distinct pattern so it is
  // not served from the compilation cache.
  const re = /<script|<style|<meta/i;
  assertNull(re.exec(""));

  const boundaries = [0, 1, 14, 15, 16, 17, 30, 31, 32, 33];
  const matches = [
    "<script", "<SCRIPT", "<ScRiPt",
    "<style", "<STYLE", "<StYlE",
    "<meta", "<META", "<MeTa",
  ];
  for (const offset of boundaries) {
    const pad = "a".repeat(offset);
    for (const target of matches) {
      // Match at very end of subject.
      const atEnd = pad + target;
      assertEquals(offset, re.exec(atEnd).index);
      assertEquals(offset, re.exec(makeExternal(atEnd)).index);
      // Match followed by trailing content.
      const withTail = atEnd + ">tail</div>";
      assertEquals(offset, re.exec(withTail).index);
      assertEquals(offset, re.exec(makeExternal(withTail)).index);
    }
  }

  // Non-matching HTML with many '<' and near-miss prefixes across boundaries.
  const noMatch =
    '<li data-id="1"><div class="view"><input class="toggle"><label>' +
    '<scrip><styl><met></script_no><span class="list">ok</span></label>' +
    '</div></li>';
  assertNull(re.exec(noMatch));
  assertNull(re.exec(makeExternal(noMatch)));
  assertEquals(noMatch.length, re.exec(noMatch + "<META").index);
  assertEquals(noMatch.length, re.exec(makeExternal(noMatch + "<META")).index);

  // Case-sensitive variant.
  const reCase = /<script|<style|<link/;
  assertNull(reCase.exec(""));
  assertNull(reCase.exec("x".repeat(32) + "<SCRIPT<STYLE<LINK"));
  assertEquals(16, reCase.exec("x".repeat(16) + "<link").index);
  assertEquals(31, reCase.exec("x".repeat(31) + "<style").index);
  assertEquals(33, reCase.exec("x".repeat(33) + "<script").index);

  // Latin-1 high-bit folding (0xbc & 0x7f == 0x3c == '<').
  assertNull(re.exec("a".repeat(20) + "\u00bcscript\u00bcstyle\u00bcmeta"));
  const reHighBit = /\u00bcscript|\u00bcstyle|\u00bclink/i;
  assertNull(reHighBit.exec(""));
  assertNull(reHighBit.exec("a".repeat(20) + "<script<style<link"));
  assertEquals(17, reHighBit.exec("a".repeat(17) + "\u00bcLiNk").index);
  assertEquals(32, reHighBit.exec("a".repeat(32) + "\u00bcSCRIPT").index);

  // Broad prefix forces non-zero single lookahead position (offset 1).
  const reNonZeroOffset = /[a-z](?:script|style|link)/i;
  assertNull(reNonZeroOffset.exec(""));
  assertNull(reNonZeroOffset.exec("0".repeat(40) + "0script1style2link"));
  for (const offset of [0, 15, 16, 17, 32]) {
    assertEquals(offset, reNonZeroOffset.exec("0".repeat(offset) + "xLink").index);
  }

  // Subject dominated by '<' forces frequency collator to pick another offset.
  // Use a distinct pattern so it is not served from the compilation cache.
  const reAllLt = /<alpha|<bravo|<charlie/i;
  const allLt = "<".repeat(64);
  assertNull(reAllLt.exec(allLt));
  assertEquals(64, reAllLt.exec(allLt + "<BrAvO").index);
}
