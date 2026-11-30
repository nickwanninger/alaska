#include <gtest/gtest.h>
#include <ck/ring.h>

TEST(Ring, FifoOrder) {
  ck::ring<int> r(3);
  EXPECT_TRUE(r.is_empty());
  r.push(1);
  r.push(2);
  r.push(3);
  EXPECT_TRUE(r.is_full());
  EXPECT_EQ(r.pop(), 1);
  r.push(4);  // wraps around
  EXPECT_EQ(r.peek(), 2);
  EXPECT_EQ(r.pop(), 2);
  EXPECT_EQ(r.pop(), 3);
  EXPECT_EQ(r.pop(), 4);
  EXPECT_TRUE(r.is_empty());
}

TEST(Ring, ZeroCapacity) {
  ck::ring<int> r(0);
  EXPECT_EQ(r.capacity(), 0u);
  EXPECT_TRUE(r.is_empty());
}
