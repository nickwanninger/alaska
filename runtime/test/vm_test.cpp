// Tests of the Svalbard VM (alaska/vm/Vm.hpp). The template allocator maps the handle table at
// the same base as the old HandleTable, so these tests run in their own process.

#include <gtest/gtest.h>

#include <alaska/vm/Vm.hpp>
#include <rt/Allocator.hpp>

#include <stdint.h>
#include <string.h>
#include <vector>

using namespace alaska;

using VmAllocator =
    alloc::Allocator<RuntimeCache, alloc::LargeHeap<alloc::SystemForeign>, vm::VmHandleMode>;


// An access through a handle, as software translation does it: fault until the entry is hot.
static void *access(void *handle) {
  auto *mapping = Mapping::from_handle(handle);
  for (int tries = 0; (mapping->get_raw_value() >> 60) != 0; tries++) {
    EXPECT_LT(tries, 4) << "the fault does not resolve";
    EXPECT_TRUE(vm::handleFault(mapping->handle_id()));
  }
  return (char *)mapping->get_pointer() + Mapping::offset_from_handle(handle);
}


static vm::State stateOf(void *handle) {
  return vm::stateOf(Mapping::from_handle(handle)->get_raw_value());
}


// Fill an object with a pattern that names it.
static void fill(void *handle, size_t size, uint32_t tag) {
  auto *words = static_cast<uint32_t *>(access(handle));
  for (size_t i = 0; i < size / 4; i++) {
    words[i] = tag * 2654435761u + uint32_t(i);
  }
}


static bool check(void *handle, size_t size, uint32_t tag) {
  auto *words = static_cast<uint32_t *>(access(handle));
  for (size_t i = 0; i < size / 4; i++) {
    if (words[i] != tag * 2654435761u + uint32_t(i)) {
      return false;
    }
  }
  return true;
}


class VmTest : public ::testing::TestWithParam<const char *> {
 public:
  void TearDown() override {
    for (void *handle : live) {
      VmAllocator::hfree(handle);
    }
    live.clear();
    ASSERT_TRUE(vm::configure("budget_kb=0"));
  }

  void *allocate(size_t size) {
    void *handle = VmAllocator::halloc(size);
    live.push_back(handle);
    return handle;
  }

  std::vector<void *> live;
};


TEST_P(VmTest, BudgetHoldsAndBytesSurvive) {
  std::string spec = std::string("budget_kb=64,") + GetParam();
  ASSERT_TRUE(vm::configure(spec.c_str()));

  // 1 MB of 64-byte objects under a 64 KB budget.
  constexpr int count = 16384;
  for (int i = 0; i < count; i++) {
    fill(allocate(64), 64, i);
    EXPECT_LE(vm::snapshot().residentBytes, 64 * 1024 + 64);
  }
  EXPECT_GT(vm::snapshot().objectsOut, uint64_t(count / 2));

  for (int i = 0; i < count; i++) {
    ASSERT_TRUE(check(live[i], 64, i)) << "object " << i;
  }
  EXPECT_GT(vm::snapshot().majorFaults, 0u);
  EXPECT_LE(vm::snapshot().residentBytes, 64 * 1024 + 64);
}


TEST_P(VmTest, FreeOfOutObjectNeedsNoSwapIn) {
  std::string spec = std::string("budget_kb=16,") + GetParam();
  ASSERT_TRUE(vm::configure(spec.c_str()));

  for (int i = 0; i < 4096; i++) {
    fill(allocate(32), 32, i);
  }
  void *out = nullptr;
  size_t index = 0;
  for (size_t i = 0; i < live.size(); i++) {
    if (stateOf(live[i]) == vm::State::Out) {
      out = live[i];
      index = i;
      break;
    }
  }
  ASSERT_NE(out, nullptr);

  EXPECT_EQ(VmAllocator::usableSize(out), 32u);
  auto before = vm::snapshot();
  VmAllocator::hfree(out);
  live.erase(live.begin() + index);
  auto after = vm::snapshot();
  EXPECT_EQ(after.outFrees, before.outFrees + 1);
  EXPECT_EQ(after.majorFaults, before.majorFaults);
}


TEST_P(VmTest, ReallocOfOutObjectCopiesItsBytes) {
  std::string spec = std::string("budget_kb=16,") + GetParam();
  ASSERT_TRUE(vm::configure(spec.c_str()));

  void *first = allocate(48);
  fill(first, 48, 7);
  for (int i = 0; i < 4096 && stateOf(first) != vm::State::Out; i++) {
    fill(allocate(48), 48, 1000 + i);
  }
  ASSERT_EQ(stateOf(first), vm::State::Out);

  void *moved = VmAllocator::hrealloc(first, 200);
  live[0] = moved;
  EXPECT_TRUE(check(moved, 48, 7));
}


INSTANTIATE_TEST_SUITE_P(Cohorts, VmTest,
                         ::testing::Values("cohort=object,store=copy", "cohort=object,store=lz4",
                                           "cohort=page,store=lz4", "cohort=reach:16,store=lz4",
                                           "cohort=reach:16,store=copy,prefetch=hot"));


// A list node holds the handle of the next node.
struct Node {
  void *next;
  uint64_t payload[5];
};


TEST(VmReach, FaultOnListHeadBringsTheList) {
  ASSERT_TRUE(vm::configure("budget_kb=32,cohort=reach:16,store=lz4"));

  // 64 lists of 16 nodes, 48 bytes each: 48 KB under a 32 KB budget. The lists are built round
  // robin, so the nodes of a list are far apart in the heap. Each node points to the next,
  // newer node: the hand visits handles in allocation order, so older nodes leave first.
  constexpr int lists = 64, length = 16;
  std::vector<void *> heads(lists, nullptr), tails(lists, nullptr);
  std::vector<void *> all;
  for (int n = 0; n < length; n++) {
    for (int l = 0; l < lists; l++) {
      void *node = VmAllocator::halloc(sizeof(Node));
      all.push_back(node);
      auto *data = static_cast<Node *>(access(node));
      data->next = nullptr;
      data->payload[0] = l;
      if (tails[l]) {
        static_cast<Node *>(access(tails[l]))->next = node;
      } else {
        heads[l] = node;
      }
      tails[l] = node;
    }
  }

  // Walk each list once; most lists are partly out by now.
  auto before = vm::snapshot();
  uint64_t sum = 0;
  for (int l = 0; l < lists; l++) {
    for (void *node = heads[l]; node; node = static_cast<Node *>(access(node))->next) {
      sum += static_cast<Node *>(access(node))->payload[0];
    }
  }
  auto after = vm::snapshot();
  EXPECT_EQ(sum, uint64_t(length) * (lists * (lists - 1) / 2));

  // With reachability cohorts a fault brings several nodes of its list.
  uint64_t majors = after.majorFaults - before.majorFaults;
  uint64_t in = after.objectsIn - before.objectsIn;
  EXPECT_GT(majors, 0u);
  EXPECT_GT(in, 2 * majors);
  EXPECT_GT(after.prefetchUsed - before.prefetchUsed, majors);

  for (void *node : all) {
    VmAllocator::hfree(node);
  }
  ASSERT_TRUE(vm::configure("budget_kb=0"));
}


// With compaction, the object pages follow the budget. Without it, the pages of a size class
// that the program stops using keep their memory: eviction frees their slots, but only objects
// of the same class can use them.
TEST(VmCompact, PagesFollowTheBudget) {
  // Off first: the pages that it leaves (all objects freed) are part of what "on" must
  // release.
  for (bool compact : {false, true}) {
    std::string spec =
        std::string("budget_kb=256,cohort=reach:16,store=lz4,compact=") + (compact ? "on" : "off");
    ASSERT_TRUE(vm::configure(spec.c_str()));

    // 2 MB of 64-byte objects, then 4 MB of 256-byte objects, then a pass over all of them.
    std::vector<std::pair<void *, size_t>> objects;
    for (int i = 0; i < 32768; i++) {
      objects.push_back({VmAllocator::halloc(64), 64});
    }
    for (int i = 0; i < 16384; i++) {
      objects.push_back({VmAllocator::halloc(256), 256});
    }
    for (size_t i = 0; i < objects.size(); i++) {
      fill(objects[i].first, objects[i].second, i);
    }
    for (size_t i = 0; i < objects.size(); i++) {
      ASSERT_TRUE(check(objects[i].first, objects[i].second, i)) << "object " << i;
    }

    // The budget, the slack, and the active page of each class.
    uintptr_t bound = 256 * 1024 * 5 / 4 + 2 * alloc::pageBytes;
    uintptr_t pageBytes = alloc::pagesInUse() * alloc::pageBytes;
    if (compact) {
      EXPECT_LE(pageBytes, bound);
    } else {
      EXPECT_GT(pageBytes, bound);
    }

    for (auto &object : objects) {
      VmAllocator::hfree(object.first);
    }
    ASSERT_TRUE(vm::configure("budget_kb=0"));
  }
}
