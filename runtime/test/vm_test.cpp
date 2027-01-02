// Tests of the Svalbard VM (alaska/vm/Vm.hpp). The template allocator maps the handle table at
// the same base as the old HandleTable, so these tests run in their own process.

#include <gtest/gtest.h>

#include <alaska/vm/CohortPage.hpp>
#include <alaska/vm/Vm.hpp>
#include <alaska/vm/WordCodec.hpp>
#include <rt/Allocator.hpp>

#include <iostream>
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

  EXPECT_EQ(VmAllocator::usableSize(out), 40u);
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
                                           "cohort=reach:16,store=copy,prefetch=hot",
                                           "cohort=near:16,store=lz4",
                                           "cohort=near:16,store=lz4,place=cohort"));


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


// A random mix of allocations, frees, reallocs, reads and writes under a small budget, checked
// against a shadow copy of every object. Each access translates the handle again, as the Yukon
// hardware does, so eviction and compaction can move any object between two operations.
class VmModel : public ::testing::TestWithParam<const char *> {};

TEST_P(VmModel, RandomOperationsKeepEveryByte) {
  std::string spec = std::string("budget_kb=128,") + GetParam();
  ASSERT_TRUE(vm::configure(spec.c_str()));

  struct Object {
    void *handle;
    std::vector<uint8_t> shadow;
  };
  std::vector<Object> objects;
  // VM_MODEL_SEED and VM_MODEL_STEPS change the run, for longer stress runs by hand.
  const char *seedText = getenv("VM_MODEL_SEED");
  const char *stepsText = getenv("VM_MODEL_STEPS");
  uint64_t state = seedText ? strtoull(seedText, nullptr, 0) : 12345;
  int steps = stepsText ? atoi(stepsText) : 200000;
  auto next = [&] {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
  };
  // Small objects most of the time, as in C programs.
  auto randomSize = [&] {
    return (next() % 8 == 0) ? 1 + next() % 2000 : 1 + next() % 120;
  };

  for (int step = 0; step < steps; step++) {
    uint64_t op = next() % 100;
    if (objects.empty() || op < 30) {
      size_t size = randomSize();
      Object object{VmAllocator::halloc(size), std::vector<uint8_t>(size)};
      // Half of the objects are random bytes, which every codec stores as a copy. The others are
      // parts of one text, so that the codecs pack them.
      static const char text[] = "Records of a store resemble each other more than they repeat. ";
      bool isText = next() % 2 == 0;
      for (size_t i = 0; i < size; i++) {
        object.shadow[i] = isText ? uint8_t(text[(step + i) % (sizeof(text) - 1)]) : uint8_t(next());
      }
      memcpy(access(object.handle), object.shadow.data(), size);
      objects.push_back(std::move(object));
      continue;
    }

    size_t index = next() % objects.size();
    Object &object = objects[index];
    if (op < 45) {
      VmAllocator::hfree(object.handle);
      objects[index] = std::move(objects.back());
      objects.pop_back();
    } else if (op < 52) {
      size_t size = randomSize();
      object.handle = VmAllocator::hrealloc(object.handle, size);
      size_t old = object.shadow.size();
      object.shadow.resize(size);
      for (size_t i = old; i < size; i++) {
        object.shadow[i] = uint8_t(next());
        static_cast<uint8_t *>(access(object.handle))[i] = object.shadow[i];
      }
    } else if (op < 62 && object.shadow.size() >= 8) {
      // Store the handle of another object, so that the reach walk finds edges.
      size_t offset = (next() % (object.shadow.size() / 8)) * 8;
      void *other = objects[next() % objects.size()].handle;
      memcpy(&object.shadow[offset], &other, sizeof(other));
      memcpy(static_cast<uint8_t *>(access(object.handle)) + offset, &other, sizeof(other));
    } else if (op < 70) {
      size_t offset = next() % object.shadow.size();
      uint8_t value = uint8_t(next());
      object.shadow[offset] = value;
      static_cast<uint8_t *>(access(object.handle))[offset] = value;
    } else {
      ASSERT_EQ(memcmp(access(object.handle), object.shadow.data(), object.shadow.size()), 0)
          << "step " << step;
    }
  }

  for (auto &object : objects) {
    ASSERT_EQ(memcmp(access(object.handle), object.shadow.data(), object.shadow.size()), 0);
    VmAllocator::hfree(object.handle);
  }
  auto counters = vm::snapshot();
  EXPECT_GT(counters.majorFaults, 0u);
  if (strstr(GetParam(), "object") == nullptr) {
    EXPECT_GT(counters.prefetched, 0u);
  }
  if (strstr(GetParam(), "place=cohort") != nullptr && strstr(GetParam(), "object") == nullptr &&
      strstr(GetParam(), "staging=off") == nullptr) {
    EXPECT_GT(counters.promotions, 0u);
  }
  if (getenv("VM_MODEL_STATS")) {
    vm::printStats("MODEL", false);
  }
  ASSERT_TRUE(vm::configure("budget_kb=0"));
}

INSTANTIATE_TEST_SUITE_P(
    Configs, VmModel,
    ::testing::Values("cohort=object,store=copy", "cohort=page,store=lz4",
                      "cohort=reach:16,store=lz4", "cohort=reach:64,store=lz4,compact=off",
                      "cohort=page,store=copy,prefetch=hot,compact_pct=90",
                      "cohort=reach:16,store=lz4,clean=on", "cohort=object,store=lz4",
                      "cohort=reach:16,store=lz4,arena=off", "cohort=near:16,store=lz4",
                      "cohort=near:16,store=lz4,place=cohort",
                      "cohort=reach:16,store=lz4,place=cohort,pause=20000",
                      "cohort=reach:64,store=copy,place=cohort,compact=off",
                      "cohort=object,store=lz4,place=cohort,compact_pct=90",
                      "cohort=near:16,store=lz4,place=cohort,prefetch=hot",
                      "cohort=reach:16,store=lz4,place=cohort,staging=off,prefetch=hot,defer=64",
                      "cohort=near:16,store=lz4,place=cohort,staging=off",
                      "cohort=reach:16,store=mixed",
                      "cohort=reach:16,store=mixed,place=cohort,rejoin=on",
                      "cohort=reach:16,store=mixed,place=cohort,staging=off,prefetch=hot,adapt=on",
                      "cohort=near:16,store=lz4,place=cohort,adapt=on",
                      "cohort=reach:16,store=lz4,place=cohort,rejoin=on,staging=off,prefetch=hot,"
                      "defer=64",
                      "cohort=reach:16,store=dict,dict_sample_kb=36,lz4_accel=4",
                      "cohort=reach:16,store=dict,dict_sample_kb=36,place=cohort,staging=off,"
                      "prefetch=hot,defer=64",
                      "cohort=reach:16,store=mixed,place=cohort,defer=64",
                      "cohort=reach:16,store=mixed,place=cohort,clean=on",
                      "cohort=object,store=mixed", "cohort=near:16,store=lz4,place=cohort,clean=on",
                      "cohort=reach:16,store=lz4,place=cohort,cohort_evict=off",
                      "cohort=reach:16,store=lz4,defer=256", "cohort=reach:16,store=lz4,defer=4096",
                      "cohort=reach:16,store=lz4,place=cohort,defer=64",
                      "cohort=near:16,store=lz4,place=cohort,"
                      "cohort_pct=90,clean=on"));


// Accesses as the Yukon hardware does them: a read faults only on INVALID, a write also on
// NO_WRITE.
static const uint8_t *hardwareRead(void *handle) {
  auto *mapping = Mapping::from_handle(handle);
  while (mapping->get_raw_value() & vm::hteInvalid) {
    EXPECT_TRUE(vm::handleFault(mapping->handle_id()));
  }
  return (const uint8_t *)mapping->get_pointer() + Mapping::offset_from_handle(handle);
}


static uint8_t *hardwareWrite(void *handle) {
  auto *mapping = Mapping::from_handle(handle);
  while (mapping->get_raw_value() & (vm::hteInvalid | vm::hteNoWrite)) {
    EXPECT_TRUE(vm::handleFault(mapping->handle_id()));
  }
  return (uint8_t *)mapping->get_pointer() + Mapping::offset_from_handle(handle);
}


// With clean=on, an object that the program only reads after its swap-in leaves again without a
// copy, and an object that it writes leaves with its new bytes.
TEST(VmClean, ReadOnlyObjectsLeaveWithoutCopy) {
  ASSERT_TRUE(vm::configure("budget_kb=64,cohort=reach:16,store=lz4,clean=on"));

  constexpr int count = 8192;
  std::vector<void *> objects;
  for (int i = 0; i < count; i++) {
    void *handle = VmAllocator::halloc(64);
    memset(hardwareWrite(handle), i & 0xff, 64);
    objects.push_back(handle);
  }

  // Three passes. In the second, every eighth object gets new bytes.
  for (int pass = 0; pass < 3; pass++) {
    for (int i = 0; i < count; i++) {
      uint8_t expected = uint8_t((i & 0xff) + (pass > 1 && i % 8 == 0 ? 1 : 0));
      const uint8_t *bytes = hardwareRead(objects[i]);
      for (int b = 0; b < 64; b++) {
        ASSERT_EQ(bytes[b], expected) << "pass " << pass << " object " << i << " byte " << b;
      }
      if (pass == 1 && i % 8 == 0) {
        memset(hardwareWrite(objects[i]), uint8_t((i & 0xff) + 1), 64);
      }
    }
  }

  auto counters = vm::snapshot();
  EXPECT_GT(counters.cleanOut, uint64_t(count));
  EXPECT_GE(counters.writeFaults, uint64_t(count / 8));

  for (void *handle : objects) {
    VmAllocator::hfree(handle);
  }
  EXPECT_EQ(vm::snapshot().storeBytes, 0u);
  ASSERT_TRUE(vm::configure("budget_kb=0"));
}


// The order, the holes and the groups of a cohort page.
TEST(CohortPage, WalksLiveObjectsInOrder) {
  alignas(alloc::pageBytes) static unsigned char memory[alloc::pageBytes];
  memset(memory, 0, sizeof(memory));
  auto *page = reinterpret_cast<vm::CohortPage *>(memory);
  page->init(false);
  EXPECT_EQ(page->first(), nullptr);

  // Objects of mixed classes until the page is full; every fifth one starts a group.
  std::vector<void *> objects;
  while (true) {
    size_t cls = objects.size() % 13;
    auto *entry = reinterpret_cast<alloc::MappingSlot *>(alloc::slabBase + 8 * objects.size());
    void *data = page->append(entry, cls, objects.size() % 5 == 0);
    if (data == nullptr) {
      break;
    }
    EXPECT_EQ(uintptr_t(data) % 16, 0u);
    EXPECT_LE(uintptr_t(data) + (cls + 1) * 16 - 8, uintptr_t(memory) + sizeof(memory));
    memset(data, 0xff, (cls + 1) * 16 - 8);
    objects.push_back(data);
  }
  ASSERT_GT(objects.size(), 400u);

  for (size_t i = 0; i < objects.size(); i++) {
    EXPECT_EQ(vm::CohortPage::classOf(objects[i]), i % 13);
    EXPECT_EQ(uintptr_t(vm::CohortPage::entryOf(objects[i])), alloc::slabBase + 8 * i);
    EXPECT_EQ(vm::CohortPage::groupOf(objects[i]), uint8_t(i / 5 + 1));
  }

  // Remove two of three objects. The walks in both directions see only the others.
  std::vector<void *> left;
  for (size_t i = 0; i < objects.size(); i++) {
    if (i % 3 == 0) {
      left.push_back(objects[i]);
    } else {
      EXPECT_FALSE(page->remove(objects[i]));
    }
  }
  void *data = page->first();
  for (size_t i = 0; i < left.size(); i++) {
    ASSERT_EQ(data, left[i]);
    EXPECT_EQ(page->before(data), i == 0 ? nullptr : left[i - 1]);
    data = page->after(data);
  }
  EXPECT_EQ(data, nullptr);

  for (size_t i = 0; i < left.size(); i++) {
    EXPECT_EQ(page->remove(left[i]), i + 1 == left.size());
  }
  EXPECT_EQ(page->liveBytes, 0u);
}


// The program uses objects in fixed sets of eight that have no relation to their allocation
// order. With place=cohort and a pause, faults in a row share a group, and the VM learns the sets:
// after some passes, a fault on one object brings the others of its set.
TEST(VmPlace, CohortsFollowTheUse) {
  constexpr int sets = 512;
  constexpr int members = 8;
  uint64_t majors[2];

  for (bool place : {false, true}) {
    std::string spec = "budget_kb=64,cohort=near:16,store=lz4,pause=1000000000,place=";
    ASSERT_TRUE(vm::configure((spec + (place ? "cohort" : "sized")).c_str()));

    std::vector<void *> objects;
    for (int i = 0; i < sets * members; i++) {
      objects.push_back(VmAllocator::halloc(64));
      fill(objects[i], 64, i);
    }

    uint64_t before = 0;
    for (int pass = 0; pass < 6; pass++) {
      before = vm::snapshot().majorFaults;
      for (int s = 0; s < sets; s++) {
        for (int m = 0; m < members; m++) {
          int index = m * sets + (s * 37) % sets;
          ASSERT_TRUE(check(objects[index], 64, index)) << "object " << index;
        }
      }
    }
    majors[place] = vm::snapshot().majorFaults - before;

    for (void *handle : objects) {
      VmAllocator::hfree(handle);
    }
    EXPECT_EQ(vm::snapshot().storeBytes, 0u);
    EXPECT_EQ(vm::snapshot().residentBytes, 0);
  }

  EXPECT_LT(majors[1], majors[0] / 4) << "sized " << majors[0] << ", cohort " << majors[1];
}


// With adapt=on, the group limit falls while the program uses one object of each group, and rises
// again when it uses all of them.
TEST(VmPlace, GroupLimitFollowsTheUsedShare) {
  constexpr int members = 16;
  // Enough sets for two decisions before the groups are single objects, which give no samples.
  constexpr int sets = 16384;
  ASSERT_TRUE(vm::configure("budget_kb=256,cohort=near:16,store=lz4,place=cohort,staging=off,"
                            "prefetch=hot,adapt=on"));
  EXPECT_EQ(vm::snapshot().groupLimit, 16u);

  std::vector<void *> objects;
  for (int i = 0; i < sets * members; i++) {
    objects.push_back(VmAllocator::halloc(64));
    fill(objects[i], 64, i);
  }

  uint64_t state = 7;
  auto visit = [&](int used, int visits) {
    for (int i = 0; i < visits; i++) {
      state = state * 6364136223846793005ull + 1442695040888963407ull;
      int first = int((state >> 33) % sets) * members;
      for (int m = 0; m < used; m++) {
        ASSERT_TRUE(check(objects[first + m], 64, first + m)) << "object " << first + m;
      }
    }
  };
  visit(1, 400000);
  EXPECT_EQ(vm::snapshot().groupLimit, 4u);
  visit(members, 200000);
  EXPECT_EQ(vm::snapshot().groupLimit, 16u);

  // Newest first, so that the next allocations get their HIDs in the order of the first ones.
  while (!objects.empty()) {
    VmAllocator::hfree(objects.back());
    objects.pop_back();
  }
  EXPECT_EQ(vm::snapshot().residentBytes, 0);
}


// The object pages stay near the budget at all times, not only after a compaction, while objects
// leave and come back many times.
TEST(VmPlace, PagesStayNearTheBudget) {
  for (bool place : {false, true}) {
    std::string spec = "budget_kb=4096,cohort=reach:16,store=lz4,place=";
    spec += place ? "cohort" : "sized";
    // VM_PLACE_KEYS adds configuration keys, and VM_PLACE_STATS prints the counters.
    if (const char *keys = getenv("VM_PLACE_KEYS")) {
      spec += std::string(",") + keys;
    }
    ASSERT_TRUE(vm::configure(spec.c_str()));

    constexpr int count = 200000;
    std::vector<void *> objects;
    for (int i = 0; i < count; i++) {
      objects.push_back(VmAllocator::halloc(48));
      fill(objects[i], 48, i);
    }

    uint64_t state = 99;
    uintptr_t peak = 0;
    uintptr_t sum = 0;
    constexpr int uses = 2000000;
    for (int i = 0; i < uses; i++) {
      state = state * 6364136223846793005ul + 1442695040888963407ul;
      int index = int((state >> 33) % count);
      // Half of the uses go to a tenth of the objects.
      if ((state >> 20) & 1) {
        index /= 10;
      }
      ASSERT_TRUE(check(objects[index], 48, index));
      sum += alloc::pagesInUse();
      if (alloc::pagesInUse() > peak) {
        peak = alloc::pagesInUse();
      }
    }
    peak *= alloc::pageBytes;
    RecordProperty(place ? "cohort_peak" : "sized_peak", int(peak));
    if (getenv("VM_PLACE_STATS")) {
      std::cout << "PAGE_PEAK=" << peak << "\nPAGE_MEAN=" << sum / uses * alloc::pageBytes
                << std::endl;
      vm::printStats("PLACE", false);
    }

    // A 48-byte object takes 64 bytes on a page. Then the slack of 25 %, and the open pages.
    EXPECT_LE(peak, 4096ul * 1024 * 64 / 48 * 5 / 4 + 8 * alloc::pageBytes);

    for (void *handle : objects) {
      VmAllocator::hfree(handle);
    }
    ASSERT_TRUE(vm::configure("budget_kb=0"));
  }
}


// A parent points to ten leaves that the program allocated before it. A leaf holds no handles,
// so without defer=N a leaf that the hand reaches before its parent leaves alone.
TEST(VmDefer, LeavesLeaveWithTheirParent) {
  constexpr int parents = 4096;
  constexpr int leaves = 10;
  double perRecord[2];

  for (bool defer : {false, true}) {
    std::string spec = "budget_kb=256,cohort=reach:16,store=lz4,defer=";
    ASSERT_TRUE(vm::configure((spec + (defer ? "64" : "0")).c_str()));

    auto before = vm::snapshot();
    std::vector<void *> objects;
    for (int p = 0; p < parents; p++) {
      void *children[leaves];
      for (int l = 0; l < leaves; l++) {
        children[l] = VmAllocator::halloc(32);
        fill(children[l], 32, l);
        objects.push_back(children[l]);
      }
      void *parent = VmAllocator::halloc(sizeof(children));
      memcpy(access(parent), children, sizeof(children));
      objects.push_back(parent);
    }
    auto after = vm::snapshot();
    perRecord[defer] =
        double(after.objectsOut - before.objectsOut) / double(after.recordsOut - before.recordsOut);

    for (void *handle : objects) {
      VmAllocator::hfree(handle);
    }
    EXPECT_EQ(vm::snapshot().storeBytes, 0u);
    ASSERT_TRUE(vm::configure("budget_kb=0"));
  }

  EXPECT_GT(perRecord[1], 8.0);
  // How many leaves the hand reaches before their parent depends on the free handle IDs that the
  // earlier tests left, so the case without defer has no fixed value.
  EXPECT_GT(perRecord[1], perRecord[0]);
}


// Records that resemble each other but do not repeat inside: a shared dictionary packs them, and
// LZ4 alone does not. Every object must come back with its bytes.
TEST(VmStore, DictionaryPacksSimilarRecords) {
  static const char text[] = "the same forty-seven letters are in every object";
  constexpr int count = 40000;
  uint64_t stored[2];

  for (bool shared : {false, true}) {
    std::string spec = "budget_kb=256,cohort=object,dict_sample_kb=36,store=";
    ASSERT_TRUE(vm::configure((spec + (shared ? "dict" : "lz4")).c_str()));

    std::vector<void *> objects;
    for (int i = 0; i < count; i++) {
      objects.push_back(VmAllocator::halloc(64));
      auto *data = static_cast<char *>(access(objects[i]));
      memcpy(data, text, 48);
      uint64_t value = uint64_t(i) * 0x9e3779b97f4a7c15ull;
      memcpy(data + 48, &value, 8);
      memset(data + 56, 0, 8);
    }
    stored[shared] = vm::snapshot().storeBytes;

    for (int i = 0; i < count; i++) {
      auto *data = static_cast<char *>(access(objects[i]));
      uint64_t value = uint64_t(i) * 0x9e3779b97f4a7c15ull;
      ASSERT_EQ(memcmp(data, text, 48), 0) << "object " << i;
      ASSERT_EQ(memcmp(data + 48, &value, 8), 0) << "object " << i;
    }
    for (void *handle : objects) {
      VmAllocator::hfree(handle);
    }
    EXPECT_EQ(vm::snapshot().storeBytes, 0u);
  }

  EXPECT_LT(stored[1], stored[0] * 2 / 3) << "lz4 " << stored[0] << ", dict " << stored[1];
}


// With staging=off and prefetch=hot, a swap-in brings its whole cohort back hot and on the same
// cohort page: the first use of the other members is no fault.
TEST(VmPlace, WholeCohortComesBackHot) {
  ASSERT_TRUE(vm::configure(
      "budget_kb=64,cohort=reach:16,store=lz4,place=cohort,staging=off,prefetch=hot"));

  // Lists of eight nodes. The hand reaches a head first, so its list leaves with it.
  constexpr int lists = 1024;
  constexpr int nodes = 8;
  std::vector<void *> heads;
  std::vector<void *> all;
  for (int l = 0; l < lists; l++) {
    void *previous = nullptr;
    for (int n = 0; n < nodes; n++) {
      void *node = VmAllocator::halloc(sizeof(Node));
      static_cast<Node *>(access(node))->next = previous;
      all.push_back(node);
      previous = node;
    }
    heads.push_back(previous);
  }

  auto before = vm::snapshot();
  for (void *head : heads) {
    for (void *node = head; node; node = static_cast<Node *>(access(node))->next) {
    }
  }
  auto after = vm::snapshot();
  EXPECT_GT(after.prefetched - before.prefetched, 0u);
  EXPECT_EQ(after.promotions, before.promotions);
  // A member that came back hot faults again only if the hand passes it before its use.
  EXPECT_LT(after.minorFaults - before.minorFaults, (after.prefetched - before.prefetched) / 4);

  for (void *node : all) {
    VmAllocator::hfree(node);
  }
  ASSERT_TRUE(vm::configure("budget_kb=0"));
}


// Every kind of word comes back, also when members of the record are gone.
TEST(WordCodec, RoundTrip) {
  uint64_t state = 7;
  auto next = [&] {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
  };

  for (int round = 0; round < 20000; round++) {
    uint32_t hids[16];
    uint32_t count = 1 + next() % 16;
    for (uint32_t i = 0; i < count; i++) {
      hids[i] = uint32_t(next()) & vm::WordCodec::hidMask;
    }

    std::vector<uint64_t> raw(2 * (1 + next() % 64));
    for (size_t i = 0; i < raw.size(); i++) {
      uint64_t value = next();
      uint64_t handle = 2UL << 62 | uint64_t(hids[value % count]) << 32;
      switch (next() % 11) {
        case 0:
          raw[i] = 0;
          break;
        case 1:
          raw[i] = i ? raw[i - 1] : 0;
          break;
        case 2:
          raw[i] = value & 0xff;
          break;
        case 3:
          raw[i] = uint32_t(value);
          break;
        case 4:
          raw[i] = (value & 0xff) * 0x0101010101010101UL;
          break;
        case 5:
          raw[i] = value & (0xffUL << (8 * (value >> 61)));
          break;
        case 6:
          raw[i] = handle;
          break;
        case 7:
          raw[i] = handle | (value >> 56);
          break;
        case 8:
          raw[i] = handle | uint32_t(value);
          break;
        case 9:
          raw[i] = 2UL << 62 | value >> 2;
          break;
        case 10:
          raw[i] = value;
          break;
      }
    }

    size_t bytes = raw.size() * 8;
    std::vector<char> packed(vm::WordCodec::bound(bytes) + 1, 0x5a);
    size_t size = vm::WordCodec::pack(hids, count, (char *)raw.data(), bytes, packed.data());
    ASSERT_LE(size, vm::WordCodec::bound(bytes));
    ASSERT_EQ(packed.back(), 0x5a);

    for (uint32_t i = 0; i < count; i++) {
      hids[i] |= uint32_t(next() & 1) << 31;
    }
    std::vector<uint64_t> back(raw.size());
    vm::WordCodec::unpack(hids, packed.data(), (char *)back.data(), bytes);
    ASSERT_EQ(raw, back) << "round " << round;
  }
}


// The memory of the store follows its live records while their sizes change. Objects of one size
// leave and die, and then larger ones take their place, so old holes never fit new records.
TEST(VmStore, MemoryFollowsTheLiveRecords) {
  ASSERT_TRUE(vm::configure("budget_kb=64,cohort=object,store=copy"));

  uint64_t moved = vm::snapshot().recordsMoved;
  uint64_t state = 5;
  std::vector<std::pair<void *, size_t>> objects;
  for (size_t size = 32; size <= 1024; size += 32) {
    // Free nine of ten objects at random, then allocate 2 MB of the new size.
    std::vector<std::pair<void *, size_t>> kept;
    for (auto &object : objects) {
      state = state * 6364136223846793005ul + 1442695040888963407ul;
      if ((state >> 40) % 10 == 0) {
        kept.push_back(object);
      } else {
        VmAllocator::hfree(object.first);
      }
    }
    objects = kept;
    for (size_t bytes = 0; bytes < 2 << 20; bytes += size) {
      objects.push_back({VmAllocator::halloc(size), size});
      fill(objects.back().first, size, uint32_t(size));
    }
    auto now = vm::snapshot();
    EXPECT_LE(now.storeMemory, now.storeBytes * 115 / 100 + 8 * 64 * 1024) << "size " << size;
  }
  EXPECT_GT(vm::snapshot().recordsMoved, moved);

  for (auto &object : objects) {
    ASSERT_TRUE(check(object.first, object.second, uint32_t(object.second)));
    VmAllocator::hfree(object.first);
  }
  EXPECT_EQ(vm::snapshot().storeBytes, 0u);
  EXPECT_LE(vm::snapshot().storeMemory, 5u * 64 * 1024);
  ASSERT_TRUE(vm::configure("budget_kb=0"));
}
