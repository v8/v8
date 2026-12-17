// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/base/ring-buffer.h"

#include "testing/gtest/include/gtest/gtest.h"

namespace v8::base {

TEST(RingBufferTest, PushAndGet) {
  RingBuffer<int, 3> buffer;
  EXPECT_TRUE(buffer.Empty());
  EXPECT_EQ(buffer.Size(), 0);
  EXPECT_EQ(buffer.Get(0), nullptr);

  buffer.Push(10);
  EXPECT_FALSE(buffer.Empty());
  EXPECT_EQ(buffer.Size(), 1);
  ASSERT_NE(buffer.Get(0), nullptr);
  EXPECT_EQ(*buffer.Get(0), 10);
  EXPECT_EQ(buffer.Get(1), nullptr);

  buffer.Push(20);
  buffer.Push(30);
  EXPECT_EQ(buffer.Size(), 3);
  EXPECT_EQ(*buffer.Get(0), 30);
  EXPECT_EQ(*buffer.Get(1), 20);
  EXPECT_EQ(*buffer.Get(2), 10);
  EXPECT_EQ(buffer.Get(3), nullptr);

  // Pushing past capacity overwrites the oldest elements while preserving
  // reverse recency order.
  buffer.Push(40);
  buffer.Push(50);
  EXPECT_EQ(buffer.Size(), 3);
  EXPECT_EQ(*buffer.Get(0), 50);
  EXPECT_EQ(*buffer.Get(1), 40);
  EXPECT_EQ(*buffer.Get(2), 30);
  EXPECT_EQ(buffer.Get(3), nullptr);

  buffer.Clear();
  EXPECT_TRUE(buffer.Empty());
  EXPECT_EQ(buffer.Size(), 0);
  EXPECT_EQ(buffer.Get(0), nullptr);
}

}  // namespace v8::base
