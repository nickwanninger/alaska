#include <gtest/gtest.h>

#include <alaska/alloc/Allocator.hpp>
#include <alaska/alloc/SizedPageHeap.hpp>
#include <alaska/alloc/SlabHandles.hpp>
#include <alaska/alloc/SystemHeap.hpp>
#include <alaska/alloc/ThreadCache.hpp>

#include <errno.h>
#include <pthread.h>
#include <set>
#include <stdint.h>
#include <string.h>
#include <thread>
#include <vector>

using namespace alaska::alloc;

using Cache = ThreadCache<SlabHandles, SizedPageHeap>;
using ThreadBoundCache = ThreadCache<SlabHandles, SizedPageHeap, ThreadOwner>;
using TestAllocator = Allocator<ThreadBoundCache, SystemHeap>;


static void *dataOf(void *handle) { return alaska::Mapping::translate(handle); }



//=========================
// Thread cache
//=========================

// Each test owns its caches and releases their storage. The old Runtime tests in this binary
// map the handle table at the same base with MAP_FIXED, so no slab may outlive a test.
class AllocCacheTest : public ::testing::Test {
 public:
  void TearDown() override {
    a.releaseStorage();
    b.releaseStorage();
  }

  Cache a;
  Cache b;
};


TEST_F(AllocCacheTest, EveryClassRoundTrips) {
  for (size_t size = 1; size < SizedPageHeap::maxSize; size++) {
    void *handle = a.alloc(size);
    ASSERT_NE(handle, nullptr) << "size " << size;
    ASSERT_TRUE(alaska::Mapping::is_handle_slow(handle));
    ASSERT_TRUE(SlabHandles::isLive(handle));

    void *data = dataOf(handle);
    ASSERT_EQ(uintptr_t(data) % 16, 0u);
    ASSERT_GE(Cache::usableSize(handle), size);
    ASSERT_LT(Cache::usableSize(handle), size + 16);
    memset(data, 0xa5, Cache::usableSize(handle));

    a.free(handle);
    ASSERT_FALSE(SlabHandles::isLive(handle));
  }
}


TEST_F(AllocCacheTest, LocalFreeReusesHandleAndSlot) {
  void *first = a.alloc(32);
  void *firstData = dataOf(first);
  a.free(first);

  void *second = a.alloc(32);
  EXPECT_EQ(second, first);
  EXPECT_EQ(dataOf(second), firstData);
  a.free(second);
}


TEST_F(AllocCacheTest, InteriorHandleIsLive) {
  void *handle = a.alloc(64);
  void *interior = (void *)(uintptr_t(handle) + 40);
  EXPECT_TRUE(SlabHandles::isLive(interior));
  a.free(handle);
  EXPECT_FALSE(SlabHandles::isLive(interior));
}


TEST_F(AllocCacheTest, NonHandlesAreNotLive) {
  int local = 0;
  EXPECT_FALSE(SlabHandles::isLive(nullptr));
  EXPECT_FALSE(SlabHandles::isLive(&local));

  // A handle whose slab was never reserved.
  EXPECT_FALSE(SlabHandles::isLive(alaska::Mapping::handle_from_hid(0x7fffff00)));
}


// More objects than one slab has mappings, so the cache grows across slabs and pages.
TEST_F(AllocCacheTest, GrowsAcrossSlabsAndPages) {
  constexpr size_t count = (slabBytes / sizeof(MappingSlot)) + 1000;

  std::vector<void *> handles;
  std::set<uintptr_t> slabs;
  std::set<uintptr_t> data;
  for (size_t i = 0; i < count; i++) {
    void *handle = a.alloc(16);
    ASSERT_NE(handle, nullptr);
    handles.push_back(handle);
    slabs.insert(uintptr_t(alaska::Mapping::from_handle(handle)) / slabBytes);
    ASSERT_TRUE(data.insert(uintptr_t(dataOf(handle))).second);
    *(size_t *)dataOf(handle) = i;
  }
  EXPECT_GE(slabs.size(), 2u);

  for (size_t i = 0; i < count; i++) {
    ASSERT_EQ(*(size_t *)dataOf(handles[i]), i);
    a.free(handles[i]);
  }
}


// A free by the owning cache into a page or slab that is not active uses the owner's local
// list. A free by another cache uses the remote list.
TEST_F(AllocCacheTest, OwnerFreesIntoInactiveRegionsAreLocal) {
  constexpr size_t count = slabBytes / sizeof(MappingSlot) + 1;

  std::vector<void *> handles;
  for (size_t i = 0; i < count; i++) {
    handles.push_back(a.alloc(32));
  }

  void *first = handles[0];
  void *second = handles[1];
  auto *page = SizedPage::of(dataOf(first));
  auto *slab = Slab::of(MappingSlot::from(first));
  ASSERT_NE(a.objects.active[SizedPageHeap::sizeClass(32)], page);
  ASSERT_NE(a.handles.active, slab);

  auto *firstSlot = static_cast<Slot *>(dataOf(first)) - 1;
  a.free(first);
  EXPECT_EQ(page->available, firstSlot);
  EXPECT_EQ(page->returned, nullptr);
  EXPECT_EQ(slab->available, MappingSlot::from(first));
  EXPECT_EQ(slab->returned, nullptr);

  auto *secondSlot = static_cast<Slot *>(dataOf(second)) - 1;
  b.free(second);
  EXPECT_EQ(page->available, firstSlot);
  EXPECT_EQ(page->returned, secondSlot);
  EXPECT_EQ(slab->returned, MappingSlot::from(second));

  for (size_t i = 2; i < count; i++) {
    a.free(handles[i]);
  }
}


// Cache b frees objects of cache a. Cache a takes the slots and mappings back from the remote
// lists when its local lists run out, so it reserves no new page or slab.
TEST_F(AllocCacheTest, RemoteFreesReturnToOwner) {
  constexpr size_t count = 1000;

  std::vector<void *> handles;
  std::set<uintptr_t> pages;
  std::set<uintptr_t> slabs;
  for (size_t i = 0; i < count; i++) {
    void *handle = a.alloc(32);
    handles.push_back(handle);
    pages.insert(uintptr_t(SizedPage::of(dataOf(handle))));
    slabs.insert(uintptr_t(Slab::of(MappingSlot::from(handle))));
  }

  std::thread([&] {
    for (void *handle : handles) {
      b.free(handle);
    }
  }).join();

  for (void *handle : handles) {
    EXPECT_FALSE(SlabHandles::isLive(handle));
  }

  std::vector<void *> again;
  for (size_t i = 0; i < count; i++) {
    void *handle = a.alloc(32);
    again.push_back(handle);
    EXPECT_TRUE(pages.count(uintptr_t(SizedPage::of(dataOf(handle)))));
    EXPECT_TRUE(slabs.count(uintptr_t(Slab::of(MappingSlot::from(handle)))));
  }

  for (void *handle : again) {
    a.free(handle);
  }
}


// Several threads free into one cache's pages and slabs at the same time.
TEST_F(AllocCacheTest, ConcurrentRemoteFrees) {
  constexpr size_t threads = 4;
  constexpr size_t perThread = 5000;

  std::vector<void *> handles;
  for (size_t i = 0; i < threads * perThread; i++) {
    handles.push_back(a.alloc(1 + i % 512));
  }

  std::vector<Cache *> caches;
  for (size_t t = 0; t < threads; t++) {
    caches.push_back(new Cache());
  }

  std::vector<std::thread> workers;
  for (size_t t = 0; t < threads; t++) {
    workers.emplace_back([&, t] {
      for (size_t i = t; i < handles.size(); i += threads) {
        caches[t]->free(handles[i]);
      }
    });
  }
  for (auto &worker : workers) {
    worker.join();
  }

  for (void *handle : handles) {
    ASSERT_FALSE(SlabHandles::isLive(handle));
  }

  // Every slot and mapping must come back exactly once.
  std::set<void *> reused;
  std::set<void *> reusedData;
  for (size_t i = 0; i < handles.size(); i++) {
    void *handle = a.alloc(1 + i % 512);
    ASSERT_TRUE(reused.insert(handle).second);
    ASSERT_TRUE(reusedData.insert(dataOf(handle)).second);
  }
  for (void *handle : reused) {
    a.free(handle);
  }

  for (auto *cache : caches) {
    cache->releaseStorage();
    delete cache;
  }
}



//=========================
// Allocator front end
//=========================

// These tests use the per-thread caches, which keep their storage for the life of the process.
TEST(AllocatorTest, SizeRouting) {
  void *small = TestAllocator::halloc(SizedPageHeap::maxSize - 1);
  void *large = TestAllocator::halloc(SizedPageHeap::maxSize);
  void *empty = TestAllocator::halloc(0);

  EXPECT_TRUE(alaska::Mapping::is_handle_slow(small));
  EXPECT_FALSE(alaska::Mapping::is_handle_slow(large));
  EXPECT_NE(empty, nullptr);
  EXPECT_FALSE(alaska::Mapping::is_handle_slow(empty));
  EXPECT_GE(TestAllocator::usableSize(large), SizedPageHeap::maxSize);

  TestAllocator::hfree(small);
  TestAllocator::hfree(large);
  TestAllocator::hfree(empty);
  TestAllocator::hfree(nullptr);
}


TEST(AllocatorTest, CallocZeroesAndChecksOverflow) {
  void *reuse = TestAllocator::halloc(256);
  memset(dataOf(reuse), 0xff, 256);
  TestAllocator::hfree(reuse);

  auto *zeroed = (unsigned char *)TestAllocator::hcalloc(16, 16);
  ASSERT_EQ(zeroed, reuse);
  for (size_t i = 0; i < 256; i++) {
    ASSERT_EQ(((unsigned char *)dataOf(zeroed))[i], 0);
  }
  TestAllocator::hfree(zeroed);

  errno = 0;
  EXPECT_EQ(TestAllocator::hcalloc(SIZE_MAX / 2, 3), nullptr);
  EXPECT_EQ(errno, ENOMEM);
}


TEST(AllocatorTest, ReallocKeepsHandleInSameClass) {
  void *handle = TestAllocator::halloc(20);
  EXPECT_EQ(TestAllocator::hrealloc(handle, 32), handle);
  EXPECT_EQ(TestAllocator::hrealloc(handle, 17), handle);
  TestAllocator::hfree(handle);
}


TEST(AllocatorTest, ReallocCopiesAcrossClassesAndHeaps) {
  void *handle = TestAllocator::halloc(32);
  memset(dataOf(handle), 0x11, 32);

  void *grown = TestAllocator::hrealloc(handle, 1000);
  ASSERT_TRUE(alaska::Mapping::is_handle_slow(grown));
  for (size_t i = 0; i < 32; i++) {
    ASSERT_EQ(((unsigned char *)dataOf(grown))[i], 0x11);
  }

  void *large = TestAllocator::hrealloc(grown, 100000);
  ASSERT_FALSE(alaska::Mapping::is_handle_slow(large));
  for (size_t i = 0; i < 32; i++) {
    ASSERT_EQ(((unsigned char *)large)[i], 0x11);
  }

  void *shrunk = TestAllocator::hrealloc(large, 8);
  ASSERT_TRUE(alaska::Mapping::is_handle_slow(shrunk));
  for (size_t i = 0; i < 8; i++) {
    ASSERT_EQ(((unsigned char *)dataOf(shrunk))[i], 0x11);
  }

  EXPECT_EQ(TestAllocator::hrealloc(shrunk, 0), nullptr);
}


// A new thread's cache is zero until its first allocation attaches it.
TEST(AllocatorTest, NewThreadCacheIsZero) {
  std::thread([&] {
    auto &cache = TestAllocator::local();
    EXPECT_EQ(cache.handles.active, nullptr);

    void *handle = TestAllocator::halloc(48);
    EXPECT_NE(cache.handles.active, nullptr);
    TestAllocator::hfree(handle);
  }).join();
}


// A thread that exits gives its cache state to the idle list, and the next thread that
// allocates takes it over.
TEST(AllocatorTest, ExitedThreadCacheIsAdopted) {
  Slab *slab = nullptr;
  void *survivor = nullptr;
  std::thread([&] {
    survivor = TestAllocator::halloc(48);
    slab = TestAllocator::local().handles.active;
  }).join();

  std::thread([&] {
    void *handle = TestAllocator::halloc(48);
    EXPECT_EQ(TestAllocator::local().handles.active, slab);
    EXPECT_TRUE(SlabHandles::isLive(survivor));
    TestAllocator::hfree(survivor);
    TestAllocator::hfree(handle);
  }).join();

  EXPECT_FALSE(SlabHandles::isLive(survivor));
}
