#include <gtest/gtest.h>

#include <alaska/alloc/Allocator.hpp>
#include <alaska/alloc/PackedPageHeap.hpp>
#include <alaska/alloc/SizedPageHeap.hpp>
#include <alaska/alloc/SlabHandles.hpp>
#include <alaska/alloc/LargeHeap.hpp>
#include <alaska/alloc/ThreadCache.hpp>

#include <errno.h>
#include <pthread.h>
#include <set>
#include <stdint.h>
#include <string.h>
#include <thread>
#include <vector>

using namespace alaska::alloc;

using ThreadBoundCache = ThreadCache<SlabHandles, SizedPageHeap, ThreadOwner>;
using TestLarge = LargeHeap<SystemForeign>;
using TestAllocator = Allocator<ThreadBoundCache, TestLarge>;
using StubAllocator = Allocator<ThreadBoundCache, TestLarge, PointerMode>;


static void *dataOf(void *handle) { return alaska::Mapping::translate(handle); }



//=========================
// Thread cache
//=========================

// Each test runs on every page layout. Each test owns its caches and releases their storage.
template <class Heap>
class AllocCacheTest : public ::testing::Test {
 public:
  using Cache = ThreadCache<SlabHandles, Heap>;
  using Page = typename Heap::PageType;

  void TearDown() override {
    this->a.releaseStorage();
    this->b.releaseStorage();
  }

  Cache a;
  Cache b;
};

using PageLayouts = ::testing::Types<SizedPageHeap, PackedPageHeap>;
TYPED_TEST_SUITE(AllocCacheTest, PageLayouts);


TYPED_TEST(AllocCacheTest, EveryClassRoundTrips) {
  for (size_t size = 1; size < TypeParam::maxSize; size++) {
    void *handle = this->a.alloc(size);
    ASSERT_NE(handle, nullptr) << "size " << size;
    ASSERT_TRUE(alaska::Mapping::is_handle_slow(handle));
    ASSERT_TRUE(SlabHandles::isLive(handle));

    void *data = dataOf(handle);
    ASSERT_EQ(uintptr_t(data) % 16, 0u);
    ASSERT_GE(TestFixture::Cache::usableSize(handle), size);
    ASSERT_LT(TestFixture::Cache::usableSize(handle), size + 16);
    uintptr_t page = uintptr_t(TestFixture::Page::of(data));
    ASSERT_LE(uintptr_t(data) + TestFixture::Cache::usableSize(handle), page + pageBytes);
    memset(data, 0xa5, TestFixture::Cache::usableSize(handle));

    this->a.free(handle);
    ASSERT_FALSE(SlabHandles::isLive(handle));
  }
}


// Fill several whole pages of each class with a pattern per object. An object that overlaps
// another object, a header, or the descriptor breaks a pattern or the free lists.
TYPED_TEST(AllocCacheTest, FullPagesKeepObjectsApart) {
  for (size_t size : {16, 48, 160, 1008, 4080}) {
    size_t count = 3 * pageBytes / size;
    std::vector<void *> handles;
    for (size_t i = 0; i < count; i++) {
      void *handle = this->a.alloc(size);
      ASSERT_NE(handle, nullptr);
      memset(dataOf(handle), int(i & 0xff), size);
      handles.push_back(handle);
    }

    for (size_t i = 0; i < count; i++) {
      auto *bytes = static_cast<unsigned char *>(dataOf(handles[i]));
      for (size_t j = 0; j < size; j++) {
        ASSERT_EQ(bytes[j], i & 0xff) << "size " << size << " object " << i << " byte " << j;
      }
      this->a.free(handles[i]);
    }
  }
}


TYPED_TEST(AllocCacheTest, LocalFreeReusesHandleAndSlot) {
  void *first = this->a.alloc(32);
  void *firstData = dataOf(first);
  this->a.free(first);

  void *second = this->a.alloc(32);
  EXPECT_EQ(second, first);
  EXPECT_EQ(dataOf(second), firstData);
  this->a.free(second);
}


TYPED_TEST(AllocCacheTest, InteriorHandleIsLive) {
  void *handle = this->a.alloc(64);
  void *interior = (void *)(uintptr_t(handle) + 40);
  EXPECT_TRUE(SlabHandles::isLive(interior));
  this->a.free(handle);
  EXPECT_FALSE(SlabHandles::isLive(interior));
}


TYPED_TEST(AllocCacheTest, NonHandlesAreNotLive) {
  int local = 0;
  EXPECT_FALSE(SlabHandles::isLive(nullptr));
  EXPECT_FALSE(SlabHandles::isLive(&local));

  // A handle whose slab was never reserved.
  EXPECT_FALSE(SlabHandles::isLive(alaska::Mapping::handle_from_hid(0x7fffff00)));
}


// More objects than one slab has mappings, so the cache grows across slabs and pages.
TYPED_TEST(AllocCacheTest, GrowsAcrossSlabsAndPages) {
  constexpr size_t count = (slabBytes / sizeof(MappingSlot)) + 1000;

  std::vector<void *> handles;
  std::set<uintptr_t> slabs;
  std::set<uintptr_t> data;
  for (size_t i = 0; i < count; i++) {
    void *handle = this->a.alloc(16);
    ASSERT_NE(handle, nullptr);
    handles.push_back(handle);
    slabs.insert(uintptr_t(alaska::Mapping::from_handle(handle)) / slabBytes);
    ASSERT_TRUE(data.insert(uintptr_t(dataOf(handle))).second);
    *(size_t *)dataOf(handle) = i;
  }
  EXPECT_GE(slabs.size(), 2u);

  for (size_t i = 0; i < count; i++) {
    ASSERT_EQ(*(size_t *)dataOf(handles[i]), i);
    this->a.free(handles[i]);
  }
}


// A free by the owning cache into a page or slab that is not active uses the owner's local
// list. A free by another cache uses the remote list.
TYPED_TEST(AllocCacheTest, OwnerFreesIntoInactiveRegionsAreLocal) {
  constexpr size_t count = slabBytes / sizeof(MappingSlot) + 1;

  std::vector<void *> handles;
  for (size_t i = 0; i < count; i++) {
    handles.push_back(this->a.alloc(32));
  }

  void *first = handles[0];
  void *second = handles[1];
  auto *page = TestFixture::Page::of(dataOf(first));
  auto *slab = Slab::of(MappingSlot::from(first));
  ASSERT_NE(this->a.objects.active[TypeParam::sizeClass(32)], page);
  ASSERT_NE(this->a.handles.active, slab);

  auto *firstSlot = page->headerOf(dataOf(first));
  this->a.free(first);
  EXPECT_EQ(page->available, firstSlot);
  EXPECT_EQ(page->returned, nullptr);
  EXPECT_EQ(slab->available, MappingSlot::from(first));
  EXPECT_EQ(slab->returned, nullptr);

  auto *secondSlot = page->headerOf(dataOf(second));
  this->b.free(second);
  EXPECT_EQ(page->available, firstSlot);
  EXPECT_EQ(page->returned, secondSlot);
  EXPECT_EQ(slab->returned, MappingSlot::from(second));

  for (size_t i = 2; i < count; i++) {
    this->a.free(handles[i]);
  }
}


// Cache b frees objects of cache a. Cache a takes the slots and mappings back from the remote
// lists when its local lists run out, so it reserves no new page or slab.
TYPED_TEST(AllocCacheTest, RemoteFreesReturnToOwner) {
  constexpr size_t count = 1000;

  std::vector<void *> handles;
  std::set<uintptr_t> pages;
  std::set<uintptr_t> slabs;
  for (size_t i = 0; i < count; i++) {
    void *handle = this->a.alloc(32);
    handles.push_back(handle);
    pages.insert(uintptr_t(TestFixture::Page::of(dataOf(handle))));
    slabs.insert(uintptr_t(Slab::of(MappingSlot::from(handle))));
  }

  std::thread([&] {
    for (void *handle : handles) {
      this->b.free(handle);
    }
  }).join();

  for (void *handle : handles) {
    EXPECT_FALSE(SlabHandles::isLive(handle));
  }

  std::vector<void *> again;
  for (size_t i = 0; i < count; i++) {
    void *handle = this->a.alloc(32);
    again.push_back(handle);
    EXPECT_TRUE(pages.count(uintptr_t(TestFixture::Page::of(dataOf(handle)))));
    EXPECT_TRUE(slabs.count(uintptr_t(Slab::of(MappingSlot::from(handle)))));
  }

  for (void *handle : again) {
    this->a.free(handle);
  }
}


// Several threads free into one cache's pages and slabs at the same time.
TYPED_TEST(AllocCacheTest, ConcurrentRemoteFrees) {
  constexpr size_t threads = 4;
  constexpr size_t perThread = 5000;

  std::vector<void *> handles;
  for (size_t i = 0; i < threads * perThread; i++) {
    handles.push_back(this->a.alloc(1 + i % 512));
  }

  std::vector<typename TestFixture::Cache *> caches;
  for (size_t t = 0; t < threads; t++) {
    caches.push_back(new typename TestFixture::Cache());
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
    void *handle = this->a.alloc(1 + i % 512);
    ASSERT_TRUE(reused.insert(handle).second);
    ASSERT_TRUE(reusedData.insert(dataOf(handle)).second);
  }
  for (void *handle : reused) {
    this->a.free(handle);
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
  EXPECT_TRUE(alaska::Mapping::is_handle_slow(empty));
  EXPECT_NE(TestAllocator::halloc(0), empty);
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



//=========================
// Large objects
//=========================

TEST(LargeHeapTest, RunsAreAlignedAndReused) {
  void *object = TestLarge::alloc(10000);
  ASSERT_NE(object, nullptr);
  EXPECT_TRUE(TestLarge::owns(object));
  EXPECT_EQ(uintptr_t(object) % 16, 0u);
  EXPECT_GE(TestLarge::usableSize(object), 10000u);
  memset(object, 0x5a, 10000);
  TestLarge::free(object);

  // A run of the same length comes back from its free list.
  void *again = TestLarge::alloc(10000);
  EXPECT_EQ(again, object);
  TestLarge::free(again);

  for (size_t alignment : {32, 4096, 65536}) {
    void *aligned = TestLarge::allocAligned(alignment, 5000);
    ASSERT_NE(aligned, nullptr);
    EXPECT_EQ(uintptr_t(aligned) % alignment, 0u) << alignment;
    EXPECT_GE(TestLarge::usableSize(aligned), 5000u);
    memset(aligned, 1, 5000);
    TestLarge::free(aligned);
  }
}


TEST(LargeHeapTest, CallocReadsZeroAfterReuse) {
  auto *dirty = static_cast<unsigned char *>(TestLarge::alloc(3 * 4096));
  memset(dirty, 0xff, 3 * 4096);
  TestLarge::free(dirty);

  auto *zeroed = static_cast<unsigned char *>(TestLarge::calloc(3 * 4096));
  ASSERT_EQ(zeroed, dirty);
  for (size_t i = 0; i < 3 * 4096; i++) {
    ASSERT_EQ(zeroed[i], 0) << i;
  }
  TestLarge::free(zeroed);
}


TEST(LargeHeapTest, LongRunsSplit) {
  // 101 pages: the header and 100 pages of object.
  void *big = TestLarge::alloc(100 * 4096);
  TestLarge::free(big);

  // 81 pages split the long run, and its last 20 pages go to the free list of their length.
  void *first = TestLarge::alloc(80 * 4096);
  EXPECT_EQ(first, big);
  void *rest = TestLarge::alloc(20 * 4096 - 16);
  EXPECT_EQ(uintptr_t(rest), uintptr_t(big) + 81 * 4096);
  TestLarge::free(first);
  TestLarge::free(rest);
}


TEST(LargeHeapTest, ForeignPointersGoToLibc) {
  void *foreign = ::malloc(100);
  EXPECT_FALSE(TestLarge::owns(foreign));
  EXPECT_GE(TestAllocator::usableSize(foreign), 100u);

  void *grown = TestAllocator::hrealloc(foreign, 50000);
  ASSERT_NE(grown, nullptr);
  EXPECT_FALSE(TestLarge::owns(grown));
  TestAllocator::hfree(grown);
}


TEST(AllocatorTest, AlignedRequests) {
  void *small = TestAllocator::hallocAligned(16, 100);
  EXPECT_TRUE(alaska::Mapping::is_handle_slow(small));
  void *big = TestAllocator::hallocAligned(64, 100);
  EXPECT_FALSE(alaska::Mapping::is_handle_slow(big));
  EXPECT_EQ(uintptr_t(big) % 64, 0u);
  TestAllocator::hfree(small);
  TestAllocator::hfree(big);
}



//=========================
// Pointer mode
//=========================

TEST(StubAllocatorTest, ObjectsKeepMappings) {
  auto *object = static_cast<unsigned char *>(StubAllocator::halloc(40));
  ASSERT_NE(object, nullptr);
  EXPECT_FALSE(alaska::Mapping::is_handle_slow(object));
  EXPECT_TRUE(isPageAddress(uintptr_t(object)));
  EXPECT_EQ(StubAllocator::usableSize(object), 48u);

  // The object's mapping is live and points at it.
  MappingSlot *mapping = ThreadBoundCache::ObjectPolicy::mappingOf(object);
  EXPECT_EQ(mapping->mapping.get_pointer(), object);
  EXPECT_TRUE(SlabHandles::isLive(mapping->mapping.to_handle(0)));

  memset(object, 7, 40);
  auto *grown = static_cast<unsigned char *>(StubAllocator::hrealloc(object, 200));
  ASSERT_NE(grown, object);
  EXPECT_EQ(grown[39], 7);
  EXPECT_FALSE(SlabHandles::isLive(mapping->mapping.to_handle(0)));

  auto *large = static_cast<unsigned char *>(StubAllocator::hrealloc(grown, 20000));
  EXPECT_FALSE(isPageAddress(uintptr_t(large)));
  EXPECT_EQ(large[39], 7);
  StubAllocator::hfree(large);

  auto *zeroed = static_cast<unsigned char *>(StubAllocator::hcalloc(4, 8));
  for (int i = 0; i < 32; i++) {
    ASSERT_EQ(zeroed[i], 0);
  }
  StubAllocator::hfree(zeroed);
}
