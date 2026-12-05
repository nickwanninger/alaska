#include <gtest/gtest.h>
#include <alaska.h>
#include <algorithm>
#include <set>
#include <stdlib.h>
#include <vector>
#include <alaska/core/Runtime.hpp>
#include <alaska/core/ThreadCache.hpp>
#include <alaska/heaps/Heap.hpp>
#include <alaska/heaps/ImmixPage.hpp>

// These tests check the ImmixPage heap through ThreadCache. They pass
// trivially when ThreadCache uses SizedPage (use_immix_heap is false).
class ImmixTest : public ::testing::Test {
 public:
  void SetUp() override {
    t1 = rt.new_threadcache();
    t2 = rt.new_threadcache();
  }
  void TearDown() override {
    rt.del_threadcache(t1);
    rt.del_threadcache(t2);
  }

  static char *data(void *handle) { return (char *)alaska::Mapping::translate(handle); }

  alaska::Runtime rt;
  alaska::ThreadCache *t1, *t2;
};



TEST_F(ImmixTest, SlotSize) {
  EXPECT_EQ(alaska::ImmixPage::slot_size(1), 24);
  EXPECT_EQ(alaska::ImmixPage::slot_size(16), 24);
  EXPECT_EQ(alaska::ImmixPage::slot_size(17), 40);
  EXPECT_EQ(alaska::ImmixPage::slot_size(4095), 4104);
}


// Live objects of mixed sizes never overlap, their data is 8-aligned, and the
// usable size covers the request.
TEST_F(ImmixTest, LiveObjectsDoNotOverlap) {
  srand(1);
  std::vector<std::pair<char *, size_t>> live;
  std::vector<void *> handles;
  for (int i = 0; i < 20000; i++) {
    size_t size = 1 + rand() % (alaska::max_large_size - 1);
    if (i % 4 != 0) size = 1 + rand() % 200;
    void *h = t1->halloc(size);
    ASSERT_NE(h, nullptr);
    ASSERT_GE(t1->get_size(h), size);
    ASSERT_EQ((uintptr_t)data(h) % 8, 0);
    handles.push_back(h);
    live.push_back({data(h), size});

    // Free about a third of the objects to make holes.
    if (rand() % 3 == 0) {
      size_t victim = rand() % handles.size();
      t1->hfree(handles[victim]);
      handles.erase(handles.begin() + victim);
      live.erase(live.begin() + victim);
    }
  }

  std::sort(live.begin(), live.end());
  for (size_t i = 1; i < live.size(); i++) {
    ASSERT_LE(live[i - 1].first + live[i - 1].second, live[i].first)
        << "objects " << i - 1 << " and " << i;
  }
  for (void *h : handles) {
    t1->hfree(h);
  }
}


// The contents of an object stay intact while other objects come and go.
TEST_F(ImmixTest, ContentsSurviveChurn) {
  std::vector<void *> keep;
  for (int i = 0; i < 5000; i++) {
    void *h = t1->halloc(48);
    memset(data(h), i & 0xff, 48);
    keep.push_back(h);
    t1->hfree(t1->halloc(24 + (i % 300)));
  }
  for (int i = 0; i < 5000; i++) {
    for (int b = 0; b < 48; b++) {
      ASSERT_EQ((unsigned char)data(keep[i])[b], i & 0xff);
    }
    t1->hfree(keep[i]);
  }
}


// Freed lines are reused: a second round of allocations after freeing the
// first round lands in the memory of the first round.
TEST_F(ImmixTest, FreedLinesAreReused) {
  if (!alaska::use_immix_heap) GTEST_SKIP();

  size_t count = 4 * alaska::page_size / 64;
  std::vector<void *> first;
  std::set<char *> addresses;
  for (size_t i = 0; i < count; i++) {
    first.push_back(t1->halloc(56));
    addresses.insert(data(first.back()));
  }
  for (void *h : first) {
    t1->hfree(h);
  }

  size_t reused = 0;
  std::vector<void *> second;
  for (size_t i = 0; i < count; i++) {
    second.push_back(t1->halloc(56));
    reused += addresses.count(data(second.back()));
  }
  EXPECT_GT(reused, count / 2);
  for (void *h : second) {
    t1->hfree(h);
  }
}


// Objects that another thread cache frees are reused after the owner drains
// the remote list.
TEST_F(ImmixTest, RemoteFreesAreReused) {
  if (!alaska::use_immix_heap) GTEST_SKIP();

  size_t count = 4 * alaska::page_size / 64;
  std::vector<void *> first;
  std::set<char *> addresses;
  for (size_t i = 0; i < count; i++) {
    first.push_back(t1->halloc(56));
    addresses.insert(data(first.back()));
  }
  for (void *h : first) {
    t2->hfree(h);
  }

  size_t reused = 0;
  std::vector<void *> second;
  for (size_t i = 0; i < 2 * count; i++) {
    second.push_back(t1->halloc(56));
    reused += addresses.count(data(second.back()));
  }
  EXPECT_GT(reused, count / 2);
  for (void *h : second) {
    t1->hfree(h);
  }
}


// The stub (pointer) interface uses the same heap.
TEST_F(ImmixTest, MallocAndFree) {
  std::vector<char *> ptrs;
  for (int i = 1; i < 2000; i++) {
    char *p = (char *)t1->malloc(i);
    ASSERT_NE(p, nullptr);
    ASSERT_GE(t1->get_size(p), (size_t)i);
    memset(p, 0xab, i);
    ptrs.push_back(p);
  }
  for (char *p : ptrs) {
    t1->free(p);
  }
}
