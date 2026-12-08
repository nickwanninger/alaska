#include <gtest/gtest.h>
#include <alaska.h>
#include "alaska/heaps/HeapPage.hpp"
#include "alaska/util/Logger.hpp"
#include "gtest/gtest.h"
#include <vector>
#include <malloc.h>
#include <string.h>
#include <alaska/heaps/Heap.hpp>

#include <alaska/core/ThreadCache.hpp>
#include <alaska/core/Runtime.hpp>

class ThreadCacheTest : public ::testing::Test {
 public:
  void SetUp() override {
    t1 = rt.new_threadcache();
    t2 = rt.new_threadcache();
  }
  void TearDown() override {
    rt.del_threadcache(t1);
    rt.del_threadcache(t2);
  }


  // We need a runtime here to manage things like the heap, and the
  // construction and management of threadcaches.
  alaska::Runtime rt;

  // The tests each have two thread caches. Note we don't have two
  // threads in this test fixture, as thread caches are technically
  // not directly associated with threads in the core runtime.
  // Instead, we just have two thread caches which we treat as two
  // different threads logically
  alaska::ThreadCache *t1, *t2;
};



TEST_F(ThreadCacheTest, Sanity) {
  // This test is just to make sure that the runtime and thread caches
  // are initialized correctly.
}

TEST_F(ThreadCacheTest, Halloc) {
  void *h = t1->halloc(16);
  ASSERT_NE(h, nullptr);
}


TEST_F(ThreadCacheTest, HallocZeroIsNull) {
  void *h = t1->halloc(0);
  ASSERT_EQ(h, nullptr);
}

TEST_F(ThreadCacheTest, HallocUnique) {
  void *h1 = t1->halloc(16);
  void *h2 = t1->halloc(16);
  ASSERT_NE(h1, h2);
}


TEST_F(ThreadCacheTest, HallocFreeHallocRemote) {
  size_t size = 16;
  // Allocate one handle
  void *h1 = t1->halloc(size);
  // Translate it...
  void *p1 = alaska::Mapping::translate(h1);

  // Free it REMOTELY (on t2)
  t2->hfree(h1);

  // Then allocate another handle. The threadcache should return the same backing memory
  void *h2 = t1->halloc(size);
  // Translate it to get the backing address
  void *p2 = alaska::Mapping::translate(h2);

  // The old (UAF) backing address should not be the same because of the remote free.
  ASSERT_NE(p1, p2);
  // TODO: we currently don't care about handle equality here

  // NOTE: this test only makes sense in this controlled environment.
}




// A local free keeps the mapping with the slot, so the next allocation of
// the size class returns the same handle and the same backing memory.
TEST_F(ThreadCacheTest, HfreeHallocReusesHandle) {
  void *h1 = t1->halloc(16);
  void *p1 = alaska::Mapping::translate(h1);
  t1->hfree(h1);

  auto *header = alaska::ObjectHeader::from(p1);
  ASSERT_TRUE(header->has_retained_mapping());
  ASSERT_FALSE(header->is_active());

  void *h2 = t1->halloc(16);
  ASSERT_EQ(h1, h2);
  ASSERT_EQ(p1, alaska::Mapping::translate(h2));
  ASSERT_TRUE(header->is_active());
}


// A slot that keeps a mapping gives it back to the handle table when it
// is released by drop_retained_mappings.
TEST_F(ThreadCacheTest, DropRetainedMappings) {
  void *h1 = t1->halloc(16);
  void *p1 = alaska::Mapping::translate(h1);
  t1->hfree(h1);

  auto *page = static_cast<alaska::SizedPage *>(alaska::Heap::get_page(p1));
  ASSERT_EQ(page->drop_retained_mappings(), 1);
  ASSERT_EQ(page->drop_retained_mappings(), 0);
  ASSERT_FALSE(alaska::ObjectHeader::from(p1)->has_retained_mapping());

  // The slot has no mapping now. The allocation takes one from the handle
  // table: the released mapping is at the head of its free list.
  void *h2 = t1->halloc(16);
  ASSERT_EQ(p1, alaska::Mapping::translate(h2));
  ASSERT_EQ(h1, h2);
}


// malloc() on a slot that keeps a mapping releases the mapping to the
// handle table, so no mapping is lost.
TEST_F(ThreadCacheTest, MallocReleasesRetainedMapping) {
  void *h1 = t1->halloc(16);
  void *p1 = alaska::Mapping::translate(h1);
  t1->hfree(h1);

  void *p2 = t1->malloc(16);
  ASSERT_EQ(p1, p2);
  ASSERT_FALSE(alaska::ObjectHeader::from(p2)->has_retained_mapping());

  void *h3 = t1->halloc(16);
  ASSERT_EQ(h1, h3);
  ASSERT_NE(p1, alaska::Mapping::translate(h3));
  t1->free(p2);
}


// A mapping with a metadata bit does not stay with the slot.
TEST_F(ThreadCacheTest, PinnedMappingIsNotRetained) {
  void *h1 = t1->halloc(16);
  void *p1 = alaska::Mapping::translate(h1);
  alaska::Mapping::from_handle(h1)->set_pinned(true);
  t1->hfree(h1);
  ASSERT_FALSE(alaska::ObjectHeader::from(p1)->has_retained_mapping());
}


// Allocations after a remote free reuse the retained mappings once the
// owner swaps in the remote free list.
TEST_F(ThreadCacheTest, RemoteFreeRetainsMapping) {
  void *h1 = t1->halloc(16);
  void *p1 = alaska::Mapping::translate(h1);
  t2->hfree(h1);
  ASSERT_TRUE(alaska::ObjectHeader::from(p1)->has_retained_mapping());

  bool found = false;
  std::vector<void *> handles;
  for (int i = 0; i < 100000 && !found; i++) {
    void *h = t1->halloc(16);
    handles.push_back(h);
    if (h == h1) {
      found = true;
      ASSERT_EQ(p1, alaska::Mapping::translate(h));
    }
  }
  ASSERT_TRUE(found);
  for (void *h : handles) t1->hfree(h);
}



// Test that the thread cache can allocate 1M objects
TEST_F(ThreadCacheTest, Halloc1M) {
  size_t size = 64;
  for (int i = 0; i < 1 << 20; i++) {
    void *h = t1->halloc(size);
    ASSERT_NE(h, nullptr);
  }
}



// Test that the thread cache can allocate a large object
TEST_F(ThreadCacheTest, HallocHuge) {
  void *h = t1->halloc(1LU << 23);
  ASSERT_NE(h, nullptr);
}



// Pointers from glibc's malloc (for example from strdup or vasprintf) must go
// back to glibc.
TEST_F(ThreadCacheTest, HfreeForeignPointer) {
  char *s = strdup("foreign");
  ASSERT_NE(s, nullptr);
  t1->hfree(s);
}

TEST_F(ThreadCacheTest, FreeForeignPointer) {
  char *s = strdup("foreign");
  ASSERT_NE(s, nullptr);
  t1->free(s);
}

TEST_F(ThreadCacheTest, GetSizeForeignPointer) {
  void *p = ::malloc(100);
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(t1->get_size(p), malloc_usable_size(p));
  t1->hfree(p);
}

TEST_F(ThreadCacheTest, HreallocForeignPointer) {
  char *s = strdup("foreign");
  ASSERT_NE(s, nullptr);
  char *s2 = (char *)t1->hrealloc(s, 1 << 16);
  ASSERT_NE(s2, nullptr);
  EXPECT_STREQ(s2, "foreign");
  EXPECT_EQ(nullptr, alaska::Mapping::from_handle_safe(s2));
  t1->hfree(s2);
}

TEST_F(ThreadCacheTest, ReallocForeignPointer) {
  char *s = strdup("foreign");
  ASSERT_NE(s, nullptr);
  char *s2 = (char *)t1->realloc(s, 1 << 16);
  ASSERT_NE(s2, nullptr);
  EXPECT_STREQ(s2, "foreign");
  t1->free(s2);
}

TEST_F(ThreadCacheTest, HallocAligned) {
  for (size_t align : {8, 16, 64, 4096}) {
    void *h = t1->halloc_aligned(align, 100);
    ASSERT_NE(h, nullptr);
    void *p = alaska::Mapping::translate(h);
    EXPECT_EQ((uintptr_t)p % align, 0u) << "align " << align;
    EXPECT_GE(t1->get_size(h), 100u);
    t1->hfree(h);
  }
}

TEST_F(ThreadCacheTest, MallocAligned) {
  for (size_t align : {8, 16, 64, 4096, 1 << 21}) {
    void *p = t1->malloc_aligned(align, 100);
    ASSERT_NE(p, nullptr);
    EXPECT_EQ((uintptr_t)p % align, 0u) << "align " << align;
    EXPECT_GE(t1->get_size(p), 100u);
    void *q = t1->realloc(p, 200);
    ASSERT_NE(q, nullptr);
    t1->free(q);
  }
}

// A few tests that validate that threadcache hrealloc works correctly and produces objects of the
// right size
TEST_F(ThreadCacheTest, Hrealloc) {
  void *h = t1->halloc(16);
  void *h2 = t1->hrealloc(h, 32);
  ASSERT_NE(h2, nullptr);
}

TEST_F(ThreadCacheTest, HreallocSize) {
  void *h = t1->halloc(16);
  void *h2 = t1->hrealloc(h, 32);
  ASSERT_EQ(t1->get_size(h2), 32);
}

TEST_F(ThreadCacheTest, HreallocHandleToHandle) {
  void *h = t1->halloc(16);
  void *h2 = t1->hrealloc(h, 32);
  ASSERT_NE(h2, nullptr);
}
TEST_F(ThreadCacheTest, HreallocHandleToHuge) {
  void *h = t1->halloc(16);
  void *h2 = t1->hrealloc(h, alaska::huge_object_thresh + 1);
  // The values should not be the same
  ASSERT_NE(h, h2);
  // The new object should be a huge object (not a handle)
  ASSERT_EQ(nullptr, alaska::Mapping::from_handle_safe(h2));
}

TEST_F(ThreadCacheTest, HreallocHugeToHuge) {
  void *h = t1->halloc(alaska::huge_object_thresh + 4096);
  // The old object should be a huge object (not a handle)
  ASSERT_EQ(nullptr, alaska::Mapping::from_handle_safe(h));
  void *h2 = t1->hrealloc(h, alaska::huge_object_thresh);
  // The values should not be the same
  ASSERT_NE(h, h2);
  // The new object should be a huge object (not a handle)
  ASSERT_EQ(nullptr, alaska::Mapping::from_handle_safe(h2));
}

TEST_F(ThreadCacheTest, HreallocHugeToHandle) {
  void *h = t1->halloc(alaska::huge_object_thresh + 4096);
  // The old object should be a huge object (not a handle)
  ASSERT_EQ(nullptr, alaska::Mapping::from_handle_safe(h));

  void *h2 = t1->hrealloc(h, 32);
  // The values should not be the same
  ASSERT_NE(h, h2);
  // The new object should be a handle
  ASSERT_NE(nullptr, alaska::Mapping::from_handle_safe(h2));
}



TEST_F(ThreadCacheTest, MallocWorks) {
  void *p = t1->malloc(16);
  ASSERT_NE(p, nullptr);
}

TEST_F(ThreadCacheTest, MallocUnique) {
  void *p1 = t1->malloc(16);
  void *p2 = t1->malloc(16);
  ASSERT_NE(p1, p2);

}

TEST_F(ThreadCacheTest, MallocFree) {
  void *p = t1->malloc(16);
  ASSERT_NE(p, nullptr);
  t1->free(p);

  void *p2 = t1->malloc(16);
  ASSERT_NE(p2, nullptr);
}

TEST_F(ThreadCacheTest, ReallocWorks) {
  void *p = t1->malloc(16);
  ASSERT_NE(p, nullptr);
  void *p2 = t1->realloc(p, 32);
  ASSERT_NE(p2, nullptr);
  ASSERT_NE(p, p2);  // realloc should return a new pointer
  ASSERT_EQ(t1->get_size(p2), 32);

  // Free the new pointer
  t1->free(p2);
}


TEST_F(ThreadCacheTest, HandleFaultAppliesOffset) {
  // A faulting translation of an interior handle must return base + offset, like the fast path.
  void *h = t1->halloc(64);
  auto *m = alaska::Mapping::from_handle(h);
  void *base = alaska::Mapping::translate(h);
  m->set_fault_pending(true);
  void *p = alaska::do_handle_fault_and_translate((uint64_t)h + 24);
  EXPECT_EQ(p, (void *)((uint64_t)base + 24));
  EXPECT_FALSE(m->fault_pending());
  t1->hfree(h);
}
