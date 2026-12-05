#include <gtest/gtest.h>
#include <alaska.h>
#include <string.h>
#include <vector>

#include <alaska/core/Runtime.hpp>
#include <alaska/core/ThreadCache.hpp>
#include <alaska/handles/ObjectHeader.hpp>
#include <alaska/kbe/CohortTable.hpp>
#include <alaska/kbe/Service.hpp>
#include <alaska/kbe/Strategy.hpp>

using alaska::kbe::CohortTable;

static bool parse(const char *spec, alaska::kbe::Config &c) {
  char err[128];
  return c.parse(spec, err, sizeof(err));
}

static bool strategy_ok(const char *strategy) {
  char spec[64], err[160];
  snprintf(spec, sizeof(spec), "strategy=%s", strategy);
  alaska::kbe::HeapInfo heap;
  auto *s = alaska::kbe::try_create(spec, heap, err, sizeof(err));
  if (s) {
    EXPECT_STREQ(s->strategy_name(), strategy);
    delete s;
  }
  return s != nullptr;
}

TEST(KbeConfig, Parse) {
  alaska::kbe::Config c;
  ASSERT_TRUE(parse("strategy=page:4096,budget_kb=100", c));
  EXPECT_STREQ(c.strategy, "page:4096");
  EXPECT_EQ(c.budget_kb, 100u);
  ASSERT_TRUE(parse("budget_kb=0", c));
  EXPECT_EQ(c.budget_kb, 0u);
  EXPECT_FALSE(c.measure);
  ASSERT_TRUE(parse("measure=1", c));
  EXPECT_TRUE(c.measure);
  EXPECT_EQ(c.trace, 0u);
  EXPECT_EQ(c.trace_queue, 32u);
  EXPECT_EQ(c.poll, 32u);
  ASSERT_TRUE(parse("trace=4,trace_queue=16,poll=64", c));
  EXPECT_EQ(c.trace, 4u);
  EXPECT_EQ(c.trace_queue, 16u);
  EXPECT_EQ(c.poll, 64u);
}

TEST(KbeConfig, Reject) {
  alaska::kbe::Config c;
  EXPECT_FALSE(parse("budget_kb=x", c));
  EXPECT_FALSE(parse("budget_kb=", c));
  EXPECT_FALSE(parse("budget_kb", c));
  EXPECT_FALSE(parse("strategy=", c));
  EXPECT_FALSE(parse("cohort=4", c));
  EXPECT_FALSE(parse("measure=2", c));
  EXPECT_FALSE(parse("measure=", c));
  EXPECT_FALSE(parse("trace=x", c));
  EXPECT_FALSE(parse("trace_queue=0", c));
  EXPECT_FALSE(parse("trace_queue=5000", c));
  EXPECT_FALSE(parse("poll=0", c));
}

TEST(KbeStrategy, Make) {
  EXPECT_TRUE(strategy_ok("hid:64"));
  EXPECT_TRUE(strategy_ok("page:4096"));
  EXPECT_TRUE(strategy_ok("epoch:8"));
  EXPECT_TRUE(strategy_ok("cofault:16"));
  EXPECT_TRUE(strategy_ok("bfs:64"));
  EXPECT_TRUE(strategy_ok("dfs:64"));
  EXPECT_TRUE(strategy_ok("bfs-all:64"));
  EXPECT_TRUE(strategy_ok("dfs-all:64"));
  EXPECT_TRUE(strategy_ok("sizeclass:64"));
  EXPECT_TRUE(strategy_ok("site:64"));
  EXPECT_FALSE(strategy_ok("edge:16"));  // needs measure=1
  EXPECT_FALSE(strategy_ok("hid:64:5"));
  EXPECT_FALSE(strategy_ok("gen:64:0"));
  EXPECT_FALSE(strategy_ok("hid"));
  EXPECT_FALSE(strategy_ok("hid:0"));
  EXPECT_FALSE(strategy_ok("hid:x"));
  EXPECT_FALSE(strategy_ok("page:100"));
  EXPECT_FALSE(strategy_ok("hid:3"));
  EXPECT_FALSE(strategy_ok("lru:4"));
}

TEST(KbeStrategy, MakeWithMeasure) {
  char err[160];
  alaska::kbe::HeapInfo heap;
  auto *s = alaska::kbe::try_create("strategy=edge:16,measure=1", heap, err, sizeof(err));
  ASSERT_NE(s, nullptr) << err;
  EXPECT_STREQ(s->strategy_name(), "edge:16");
  delete s;
  s = alaska::kbe::try_create("strategy=gen:64:1000", heap, err, sizeof(err));
  ASSERT_NE(s, nullptr) << err;
  EXPECT_STREQ(s->strategy_name(), "gen:64:1000");
  delete s;
  // The name records the default age.
  s = alaska::kbe::try_create("strategy=gen:64", heap, err, sizeof(err));
  ASSERT_NE(s, nullptr) << err;
  EXPECT_STREQ(s->strategy_name(), "gen:64:65536");
  delete s;
  EXPECT_FALSE(strategy_ok("trace:8"));  // needs trace=K
  s = alaska::kbe::try_create("strategy=trace:8,trace=1", heap, err, sizeof(err));
  ASSERT_NE(s, nullptr) << err;
  EXPECT_STREQ(s->strategy_name(), "trace:8");
  delete s;
}


TEST(KbeCohortTable, Membership) {
  CohortTable t;
  t.insert(5, 1);
  t.insert(6, 1);
  t.insert(7, 2);
  EXPECT_EQ(t.cohort_of(5), 1u);
  EXPECT_EQ(t.members(1), 2u);

  std::vector<uint64_t> seen;
  t.for_each_member(1, [&](uint64_t hid) { seen.push_back(hid); });
  EXPECT_EQ(seen.size(), 2u);

  EXPECT_EQ(t.remove(5), 1u);
  EXPECT_EQ(t.cohort_of(5), CohortTable::none);
  EXPECT_EQ(t.members(1), 1u);
  EXPECT_EQ(t.remove(5), CohortTable::none);

  // Insert moves a member to another cohort.
  t.insert(6, 2);
  EXPECT_EQ(t.members(1), 0u);
  EXPECT_EQ(t.members(2), 2u);
  t.remove(6);

  // Remove from the middle and the head of a list.
  t.insert(8, 2);
  t.insert(9, 2);
  t.remove(8);
  t.remove(9);
  seen.clear();
  t.for_each_member(2, [&](uint64_t hid) { seen.push_back(hid); });
  ASSERT_EQ(seen.size(), 1u);
  EXPECT_EQ(seen[0], 7u);
}


// A runtime with a service. Objects of 16 bytes; a budget of 1 KiB holds 64 of them.
class KbeTest : public ::testing::Test {
 public:
  void TearDown() override {
    if (rt) {
      for (void *h : live) tc->hfree(h);
      rt->del_threadcache(tc);
      delete rt;
    }
  }

  void start(const char *spec) {
    alaska::Configuration config;
    config.kbe = spec;
    rt = new alaska::Runtime(config);
    tc = rt->new_threadcache();
  }

  void *alloc(void) {
    void *h = tc->halloc(16);
    live.push_back(h);
    return h;
  }

  void free_handle(void *h) {
    for (size_t i = 0; i < live.size(); i++) {
      if (live[i] == h) {
        live.erase(live.begin() + i);
        break;
      }
    }
    tc->hfree(h);
  }

  // A fault, as a translation of an invalid handle makes it.
  void *fault(void *h) {
    // The fault function is pure, so a call whose result is not used is removed.
    void *p = alaska::do_handle_fault_and_translate((uint64_t)h);
    EXPECT_EQ(p, alaska::Mapping::translate(h));
    return p;
  }

  static alaska::Mapping *mapping(void *h) { return alaska::Mapping::from_handle(h); }

  // A translation: it comes to the service only if the HTE has a fault bit.
  void touch(void *h) {
    if (mapping(h)->should_software_fault()) fault(h);
  }

  // Each live handle is invalid if and only if its cohort is not resident.
  void expect_consistent(void) {
    for (void *h : live) {
      EXPECT_EQ(mapping(h)->fault_pending(), !rt->kbe->is_resident(mapping(h)))
          << "hid " << mapping(h)->handle_id();
    }
  }

  alaska::Runtime *rt = nullptr;
  alaska::ThreadCache *tc = nullptr;
  std::vector<void *> live;
};


TEST_F(KbeTest, Created) {
  start("strategy=hid:4,budget_kb=1");
  ASSERT_NE(rt->kbe, nullptr);
  EXPECT_STREQ(rt->kbe->strategy_name(), "hid:4");
  EXPECT_EQ(rt->kbe->config().budget_kb, 1u);
  void *h = alloc();
  EXPECT_EQ(alaska::ObjectHeader::from(mapping(h))->object_size(), 16u);
}


TEST_F(KbeTest, AllocEvictsOldestCohort) {
  start("strategy=hid:4,budget_kb=1");
  for (int i = 0; i < 256; i++) alloc();

  EXPECT_LE(rt->kbe->resident_bytes(), 1024u);
  EXPECT_GT(rt->kbe->resident_bytes(), 1024u - 64u);
  EXPECT_TRUE(rt->kbe->is_resident(mapping(live.back())));
  EXPECT_FALSE(rt->kbe->is_resident(mapping(live.front())));
  EXPECT_TRUE(mapping(live.front())->fault_pending());
  expect_consistent();

  auto s = rt->kbe->stats();
  EXPECT_EQ(s.faults, 0u);
  EXPECT_GT(s.evictions, 0u);
  EXPECT_EQ(s.alloc_fills, s.evictions + rt->kbe->resident_cohorts());
  EXPECT_LE(s.resident_bytes_peak, 1024u + 16u);
}


TEST_F(KbeTest, FaultMakesCohortResident) {
  start("strategy=hid:4,budget_kb=1");
  for (int i = 0; i < 256; i++) *(long *)alaska::Mapping::translate(alloc()) = i;

  void *h = live.front();
  ASSERT_TRUE(mapping(h)->fault_pending());
  uint32_t g = rt->kbe->cohort_of(mapping(h));
  size_t in_cohort = 0;
  for (void *o : live) in_cohort += rt->kbe->cohort_of(mapping(o)) == g;

  // The fault returns the object (with the offset), and the data did not change.
  void *p = alaska::do_handle_fault_and_translate((uint64_t)h + 8);
  EXPECT_EQ(p, (void *)((uint64_t)alaska::Mapping::translate(h) + 8));
  EXPECT_TRUE(rt->kbe->is_resident(mapping(h)));
  for (void *o : live)
    if (rt->kbe->cohort_of(mapping(o)) == g) EXPECT_FALSE(mapping(o)->fault_pending());
  expect_consistent();
  EXPECT_LE(rt->kbe->resident_bytes(), 1024u);

  auto s = rt->kbe->stats();
  EXPECT_EQ(s.faults, 1u);
  EXPECT_EQ(s.fault_handles, in_cohort);
  EXPECT_EQ(s.fault_bytes, in_cohort * 16);
  EXPECT_EQ(s.spurious_faults, 0u);

  for (int i = 0; i < 256; i++) EXPECT_EQ(*(long *)alaska::Mapping::translate(live[i]), i);
}


TEST_F(KbeTest, FreeLeavesCohortAndEvictionSkipsIt) {
  start("strategy=hid:4,budget_kb=1");
  for (int i = 0; i < 256; i++) alloc();

  // Free a handle in the newest cohort, which is resident and has another member.
  void *member = live[live.size() - 2];
  void *freed = live[live.size() - 3];
  auto *fm = mapping(freed);
  uint32_t g = rt->kbe->cohort_of(fm);
  ASSERT_EQ(rt->kbe->cohort_of(mapping(member)), g);
  ASSERT_TRUE(rt->kbe->is_resident(fm));
  uint64_t before = rt->kbe->resident_bytes();
  free_handle(freed);
  ASSERT_TRUE(fm->is_free());
  // hid:N cohorts are implicit, so the free HID still maps to g; its bytes leave.
  EXPECT_EQ(rt->kbe->resident_bytes(), before - 16);

  // Fault in old cohorts until cohort g is evicted.
  for (void *h : live) {
    if (!rt->kbe->is_resident(mapping(member))) break;
    if (mapping(h)->fault_pending()) fault(h);
  }
  ASSERT_FALSE(rt->kbe->is_resident(mapping(member)));
  EXPECT_TRUE(mapping(member)->fault_pending());

  // The free mapping did not change, and the free list works.
  EXPECT_TRUE(fm->is_free());
  void *again = alloc();
  EXPECT_FALSE(mapping(again)->fault_pending());
  EXPECT_TRUE(rt->kbe->is_resident(mapping(again)));
  expect_consistent();
}


TEST_F(KbeTest, NoBudgetNeverEvicts) {
  start("strategy=hid:4,budget_kb=0");
  for (int i = 0; i < 16; i++) alloc();
  // HIDs 1 to 16 are in cohorts 1 to 5 (hid / 4 + 1).
  EXPECT_EQ(rt->kbe->resident_cohorts(), 5u);
  EXPECT_EQ(rt->kbe->resident_bytes(), 16u * 16);
  auto s = rt->kbe->stats();
  EXPECT_EQ(s.resident_peak, 5u);
  EXPECT_EQ(s.evictions, 0u);
  expect_consistent();
}


TEST_F(KbeTest, PageCohortsByAddress) {
  start("strategy=page:4096,budget_kb=0");
  for (int i = 0; i < 1024; i++) alloc();
  uintptr_t base = (uintptr_t)rt->heap.base_pointer();
  for (void *h : live) {
    uintptr_t obj = (uintptr_t)alaska::Mapping::translate(h);
    EXPECT_EQ(rt->kbe->cohort_of(mapping(h)), (obj - base) / 4096 + 1);
  }
}


TEST_F(KbeTest, EpochCohortsByAllocationOrder) {
  start("strategy=epoch:4,budget_kb=0");
  for (int i = 0; i < 8; i++) alloc();
  for (int i = 0; i < 8; i++) EXPECT_EQ(rt->kbe->cohort_of(mapping(live[i])), (uint32_t)(i / 4 + 1));
  // A reused HID joins the cohort of its new allocation, not its old cohort.
  auto *m = mapping(live[0]);
  free_handle(live[0]);
  void *again = alloc();
  ASSERT_EQ(mapping(again), m);
  EXPECT_EQ(rt->kbe->cohort_of(m), 3u);
}


TEST_F(KbeTest, CofaultClustersHandlesThatFaultTogether) {
  // Each handle starts alone; 64 resident singletons fit the budget.
  start("strategy=cofault:2,budget_kb=1");
  for (int i = 0; i < 256; i++) alloc();
  void *a = live[0], *b = live[1], *c = live[2];
  ASSERT_TRUE(mapping(a)->fault_pending());
  ASSERT_NE(rt->kbe->cohort_of(mapping(a)), rt->kbe->cohort_of(mapping(b)));

  // a and b fault one after the other: they join one cluster. c starts the next.
  fault(a);
  fault(b);
  fault(c);
  EXPECT_EQ(rt->kbe->cohort_of(mapping(a)), rt->kbe->cohort_of(mapping(b)));
  EXPECT_NE(rt->kbe->cohort_of(mapping(a)), rt->kbe->cohort_of(mapping(c)));
  EXPECT_EQ(rt->kbe->stats().moves, 3u);
  expect_consistent();

  // Evict the cluster: fault in other handles.
  for (int i = 3; i < 256 && rt->kbe->is_resident(mapping(a)); i++)
    if (mapping(live[i])->fault_pending()) fault(live[i]);
  ASSERT_TRUE(mapping(a)->fault_pending());
  ASSERT_TRUE(mapping(b)->fault_pending());

  // One fault on a brings b back too.
  auto before = rt->kbe->stats();
  fault(a);
  auto after = rt->kbe->stats();
  EXPECT_EQ(after.faults - before.faults, 1u);
  EXPECT_EQ(after.fault_handles - before.fault_handles, 2u);
  EXPECT_FALSE(mapping(b)->fault_pending());
  expect_consistent();
}


TEST_F(KbeTest, MeasureOffNeverTraces) {
  start("strategy=hid:4,budget_kb=1");
  for (int i = 0; i < 256; i++) alloc();
  fault(live[3]);
  for (void *h : live) EXPECT_FALSE(mapping(h)->access_traced());
  EXPECT_EQ(rt->kbe->stats().prefetch_handles, 0u);
}


TEST_F(KbeTest, MeasurePrefetchUseAndWaste) {
  start("strategy=hid:4,budget_kb=1,measure=1");
  for (int i = 0; i < 256; i++) alloc();
  // live[3..6] are HIDs 4 to 7: all four members of one cohort, which is evicted.
  uint32_t g = rt->kbe->cohort_of(mapping(live[3]));
  for (int i = 3; i < 7; i++) ASSERT_EQ(rt->kbe->cohort_of(mapping(live[i])), g);
  ASSERT_TRUE(mapping(live[3])->fault_pending());
  // The allocations prefetched nothing: each cohort was new.
  EXPECT_EQ(rt->kbe->stats().prefetch_handles, 0u);

  // A fault on live[3]: it is valid, the other three are on probation.
  fault(live[3]);
  EXPECT_FALSE(mapping(live[3])->access_traced());
  for (int i = 4; i < 7; i++) {
    EXPECT_TRUE(mapping(live[i])->access_traced());
    EXPECT_FALSE(mapping(live[i])->fault_pending());
  }
  auto s = rt->kbe->stats();
  EXPECT_EQ(s.faults, 1u);
  EXPECT_EQ(s.fault_handles, 4u);
  EXPECT_EQ(s.prefetch_handles, 3u);
  EXPECT_EQ(s.prefetch_bytes, 3u * 16);

  // The first use of live[4] is not a fault.
  fault(live[4]);
  s = rt->kbe->stats();
  EXPECT_EQ(s.faults, 1u);
  EXPECT_EQ(s.used_handles, 1u);
  EXPECT_EQ(s.used_bytes, 16u);
  EXPECT_FALSE(mapping(live[4])->access_traced());

  // live[5] is freed while on probation: unused.
  free_handle(live[5]);
  EXPECT_EQ(rt->kbe->stats().unused_handles, 1u);

  // Evict the cohort: live[6] is still on probation, so it is unused too.
  void *last = live[5];  // was live[6]
  for (size_t i = 7; i < live.size() && rt->kbe->is_resident(mapping(last)); i++)
    if (mapping(live[i])->fault_pending()) fault(live[i]);
  ASSERT_FALSE(rt->kbe->is_resident(mapping(last)));
  EXPECT_TRUE(mapping(last)->fault_pending());
  EXPECT_FALSE(mapping(last)->access_traced());
  s = rt->kbe->stats();
  EXPECT_GE(s.unused_handles, 2u);
  // Each prefetched handle is used, unused, or still on probation.
  uint64_t probation = 0;
  for (void *h : live) probation += mapping(h)->access_traced();
  EXPECT_EQ(s.prefetch_handles, s.used_handles + s.unused_handles + probation);
  expect_consistent();
}


// A linked list of objects that hold the handle of the next object.
struct Node {
  void *next;
  long value;
};

// Make a list of the live handles: each node holds the handle of the next.
static void link_list(std::vector<void *> &live) {
  for (size_t i = 0; i < live.size(); i++) {
    auto *node = (Node *)alaska::Mapping::translate(live[i]);
    node->next = i + 1 < live.size() ? live[i + 1] : nullptr;
    node->value = (long)i;
  }
}

TEST_F(KbeTest, ReachMakesCohortsFromPointers) {
  // Each 16-byte node starts alone; 64 resident singletons fit the budget.
  start("strategy=bfs:8,budget_kb=1,measure=1");
  for (int i = 0; i < 256; i++) alloc();
  link_list(live);
  // The allocations evicted the first nodes.
  for (int i = 0; i < 32; i++) ASSERT_TRUE(mapping(live[i])->fault_pending());

  // A fault on node 4 makes a cohort of nodes 4 to 11 (the next pointers).
  fault(live[4]);
  uint32_t c4 = rt->kbe->cohort_of(mapping(live[4]));
  for (int i = 4; i < 12; i++) EXPECT_EQ(rt->kbe->cohort_of(mapping(live[i])), c4) << "node " << i;
  EXPECT_TRUE(mapping(live[12])->fault_pending());

  // A fault on node 0: nodes 0 to 3 join. Nodes 4 to 11 are resident, so they
  // stay in their cohort, but the walk goes through them to nodes 12 to 15.
  fault(live[0]);
  uint32_t c = rt->kbe->cohort_of(mapping(live[0]));
  EXPECT_NE(c, c4);
  for (int i : {0, 1, 2, 3, 12, 13, 14, 15}) {
    EXPECT_EQ(rt->kbe->cohort_of(mapping(live[i])), c) << "node " << i;
    EXPECT_FALSE(mapping(live[i])->fault_pending()) << "node " << i;
  }
  for (int i = 4; i < 12; i++) EXPECT_EQ(rt->kbe->cohort_of(mapping(live[i])), c4) << "node " << i;
  EXPECT_TRUE(mapping(live[16])->fault_pending());
  // The faulting node is clean; the other 7 members are prefetched.
  EXPECT_FALSE(mapping(live[0])->access_traced());
  for (int i : {1, 2, 3, 12, 13, 14, 15}) EXPECT_TRUE(mapping(live[i])->access_traced()) << "node " << i;
  auto s = rt->kbe->stats();
  EXPECT_EQ(s.faults, 2u);
  EXPECT_EQ(s.moves, 16u);
  EXPECT_EQ(s.prefetch_handles, 14u);
  expect_consistent();

  // The data did not change.
  for (size_t i = 0; i < live.size(); i++)
    EXPECT_EQ(((Node *)alaska::Mapping::translate(live[i]))->value, (long)i);
}


// A binary tree in heap order: node i has children 2i+1 and 2i+2.
struct Tree {
  void *left, *right;
};

// Fault on the root of a tree of 7 nodes with 3 members per cohort.
static std::vector<int> reach_tree_cohort(KbeTest &t, const char *spec) {
  t.start(spec);
  for (int i = 0; i < 7; i++) t.alloc();
  for (int i = 0; i < 7; i++) {
    auto *node = (Tree *)alaska::Mapping::translate(t.live[i]);
    node->left = 2 * i + 1 < 7 ? t.live[2 * i + 1] : nullptr;
    node->right = 2 * i + 2 < 7 ? t.live[2 * i + 2] : nullptr;
  }
  // Evict the tree: allocate 64 more objects (the budget holds 64).
  for (int i = 0; i < 64; i++) t.alloc();
  for (int i = 0; i < 7; i++) EXPECT_TRUE(KbeTest::mapping(t.live[i])->fault_pending());
  t.fault(t.live[0]);
  std::vector<int> in;
  uint32_t c = t.rt->kbe->cohort_of(KbeTest::mapping(t.live[0]));
  for (int i = 0; i < 7; i++)
    if (t.rt->kbe->cohort_of(KbeTest::mapping(t.live[i])) == c) in.push_back(i);
  return in;
}

TEST_F(KbeTest, BfsTakesTheNearestObjects) {
  EXPECT_EQ(reach_tree_cohort(*this, "strategy=bfs:3,budget_kb=1"), (std::vector<int>{0, 1, 2}));
}

TEST_F(KbeTest, DfsFollowsTheFirstPointer) {
  EXPECT_EQ(reach_tree_cohort(*this, "strategy=dfs:3,budget_kb=1"), (std::vector<int>{0, 1, 3}));
}

TEST_F(KbeTest, ReachAllTakesResidentObjects) {
  start("strategy=bfs-all:8,budget_kb=1,measure=1");
  for (int i = 0; i < 256; i++) alloc();
  link_list(live);
  for (int i = 0; i < 32; i++) ASSERT_TRUE(mapping(live[i])->fault_pending());

  // A fault on node 4 makes a cohort of nodes 4 to 11: 7 prefetches.
  fault(live[4]);
  uint32_t c4 = rt->kbe->cohort_of(mapping(live[4]));
  EXPECT_EQ(rt->kbe->stats().prefetch_handles, 7u);

  // A fault on node 0 takes nodes 0 to 7, also the resident nodes 4 to 7.
  fault(live[0]);
  uint32_t c = rt->kbe->cohort_of(mapping(live[0]));
  for (int i = 0; i < 8; i++) EXPECT_EQ(rt->kbe->cohort_of(mapping(live[i])), c) << "node " << i;
  for (int i = 8; i < 12; i++) EXPECT_EQ(rt->kbe->cohort_of(mapping(live[i])), c4) << "node " << i;
  // Only nodes 1 to 3 were invalid, so only they are new prefetches. Nodes 4
  // to 7 stay valid: node 4 (the first trigger) is clean, nodes 5 to 7 are
  // still on probation from the first fault.
  auto s = rt->kbe->stats();
  EXPECT_EQ(s.prefetch_handles, 10u);
  EXPECT_EQ(s.fault_handles, 8u + 4u);
  EXPECT_EQ(s.unused_handles, 0u);
  EXPECT_FALSE(mapping(live[4])->access_traced());
  for (int i = 5; i < 8; i++) EXPECT_TRUE(mapping(live[i])->access_traced()) << "node " << i;
  EXPECT_LE(rt->kbe->resident_bytes(), 1024u);
  expect_consistent();
}


TEST_F(KbeTest, DfsList) {
  // On a list, depth first and breadth first are the same.
  start("strategy=dfs:8,budget_kb=1");
  for (int i = 0; i < 256; i++) alloc();
  link_list(live);
  fault(live[0]);
  uint32_t c = rt->kbe->cohort_of(mapping(live[0]));
  for (int i = 0; i < 8; i++) EXPECT_EQ(rt->kbe->cohort_of(mapping(live[i])), c) << "node " << i;
  EXPECT_NE(rt->kbe->cohort_of(mapping(live[8])), c);
  expect_consistent();
}


TEST_F(KbeTest, SizeClassCohorts) {
  start("strategy=sizeclass:4,budget_kb=0");
  // Alternate 16 and 48 byte objects: each size class fills its own cohorts.
  std::vector<void *> small, big;
  for (int i = 0; i < 16; i++) {
    void *a = tc->halloc(16), *b = tc->halloc(48);
    live.push_back(a);
    live.push_back(b);
    small.push_back(a);
    big.push_back(b);
  }
  for (int i = 0; i < 16; i++) {
    EXPECT_EQ(rt->kbe->cohort_of(mapping(small[i])), rt->kbe->cohort_of(mapping(small[i / 4 * 4])));
    EXPECT_EQ(rt->kbe->cohort_of(mapping(big[i])), rt->kbe->cohort_of(mapping(big[i / 4 * 4])));
    EXPECT_NE(rt->kbe->cohort_of(mapping(small[i])), rt->kbe->cohort_of(mapping(big[i])));
  }
  EXPECT_NE(rt->kbe->cohort_of(mapping(small[0])), rt->kbe->cohort_of(mapping(small[4])));
}


TEST_F(KbeTest, GenYoungFaultBringsNurseryBack) {
  // No object is 100000 allocations old: each fault is on a young object.
  start("strategy=gen:8:100000,budget_kb=1");
  for (int i = 0; i < 256; i++) alloc();
  link_list(live);
  ASSERT_TRUE(mapping(live[0])->fault_pending());
  uint32_t nursery = rt->kbe->cohort_of(mapping(live[0]));
  fault(live[0]);
  // The nursery cohort (8 consecutive allocations) comes back as it is.
  for (int i = 0; i < 8; i++) {
    EXPECT_EQ(rt->kbe->cohort_of(mapping(live[i])), nursery) << "node " << i;
    EXPECT_FALSE(mapping(live[i])->fault_pending()) << "node " << i;
  }
  EXPECT_EQ(rt->kbe->stats().moves, 0u);
  expect_consistent();
}


TEST_F(KbeTest, GenMatureFaultUsesReachability) {
  // Nodes 0 to 155 are at least 100 allocations old at the end: mature.
  start("strategy=gen:8:100,budget_kb=1");
  for (int i = 0; i < 256; i++) alloc();
  link_list(live);
  // Node 4 is mature: its cohort is nodes 4 to 11 from the list, not its nursery.
  fault(live[4]);
  uint32_t c = rt->kbe->cohort_of(mapping(live[4]));
  EXPECT_GE(c, alaska::kbe::dynamic_base);
  for (int i = 4; i < 12; i++) EXPECT_EQ(rt->kbe->cohort_of(mapping(live[i])), c) << "node " << i;
  // Nodes 0 to 3 were in the nursery of node 4 and stay there.
  for (int i = 0; i < 4; i++) EXPECT_LT(rt->kbe->cohort_of(mapping(live[i])), alaska::kbe::dynamic_base);
  expect_consistent();
}


TEST_F(KbeTest, EdgeLearnsFollowedPointers) {
  start("strategy=edge:8,budget_kb=1,measure=1");
  for (int i = 0; i < 256; i++) alloc();
  link_list(live);
  for (int i = 0; i < 4; i++) ASSERT_TRUE(mapping(live[i])->fault_pending());
  // Fault on nodes 0, 1, 2 in list order: node 0 points to node 1, node 1 to node 2.
  fault(live[0]);
  fault(live[1]);
  fault(live[2]);
  uint32_t c = rt->kbe->cohort_of(mapping(live[0]));
  EXPECT_GE(c, alaska::kbe::dynamic_base);
  EXPECT_EQ(rt->kbe->cohort_of(mapping(live[1])), c);
  EXPECT_EQ(rt->kbe->cohort_of(mapping(live[2])), c);
  // Node 200 does not follow a pointer from the recent nodes: it stays alone.
  fault(live[200]);
  EXPECT_LT(rt->kbe->cohort_of(mapping(live[200])), alaska::kbe::dynamic_base);
  expect_consistent();

  // Evict the learned cohort; one fault brings all three back.
  for (int i = 3; i < 256 && rt->kbe->is_resident(mapping(live[0])); i++)
    if (mapping(live[i])->fault_pending()) fault(live[i]);
  ASSERT_TRUE(mapping(live[1])->fault_pending());
  auto before = rt->kbe->stats();
  fault(live[0]);
  auto after = rt->kbe->stats();
  EXPECT_EQ(after.faults - before.faults, 1u);
  EXPECT_FALSE(mapping(live[1])->fault_pending());
  EXPECT_FALSE(mapping(live[2])->fault_pending());
}


TEST_F(KbeTest, TraceRefillsAndPolls) {
  start("strategy=hid:4,trace=1,trace_queue=4,poll=8");
  for (int i = 0; i < 16; i++) alloc();
  // Each sampled, valid handle has the traced bit.
  for (void *h : live) {
    EXPECT_TRUE(mapping(h)->access_traced());
    EXPECT_FALSE(mapping(h)->fault_pending());
  }
  // The first translation of live[0] misses the HTLB model; the second hits.
  touch(live[0]);
  touch(live[0]);
  auto s = rt->kbe->stats();
  EXPECT_EQ(s.trace_pushes, 1u);
  EXPECT_EQ(s.trace_hits, 1u);
  EXPECT_TRUE(mapping(live[0])->access_traced());
  // Nine more refills: the 8th push polls a full queue of 4 (4 dropped).
  for (int i = 1; i < 10; i++) touch(live[i]);
  s = rt->kbe->stats();
  EXPECT_EQ(s.trace_pushes, 10u);
  EXPECT_EQ(s.trace_drops, 4u);
  EXPECT_EQ(s.trace_polls, 1u);
  EXPECT_EQ(s.trace_popped, 4u);
  EXPECT_EQ(s.faults, 0u);
}


// The trace does not change the faults of a strategy that does not use it.
TEST_F(KbeTest, TraceKeepsFaultsAndMeasure) {
  alaska::kbe::Stats out[2];
  const char *specs[2] = {"strategy=hid:4,budget_kb=1,measure=1",
                          "strategy=hid:4,budget_kb=1,measure=1,trace=1,trace_queue=8,poll=4"};
  for (int run = 0; run < 2; run++) {
    start(specs[run]);
    for (int i = 0; i < 256; i++) alloc();
    for (int pass = 0; pass < 3; pass++)
      for (int i = 0; i < 256; i += 3) touch(live[(i * 7 + pass) % 256]);
    expect_consistent();
    out[run] = rt->kbe->stats();
    TearDown();
    rt = nullptr;
    live.clear();
  }
  EXPECT_GT(out[0].faults, 0u);
  EXPECT_EQ(out[1].faults, out[0].faults);
  EXPECT_EQ(out[1].fault_handles, out[0].fault_handles);
  EXPECT_EQ(out[1].prefetch_handles, out[0].prefetch_handles);
  EXPECT_EQ(out[1].used_handles, out[0].used_handles);
  EXPECT_EQ(out[1].unused_handles, out[0].unused_handles);
  EXPECT_GT(out[1].trace_polls, 0u);
  EXPECT_EQ(out[0].trace_pushes, 0u);
}


TEST_F(KbeTest, TraceGroupsWindows) {
  start("strategy=trace:4,budget_kb=1,trace=1,trace_queue=32,poll=8");
  for (int i = 0; i < 256; i++) alloc();
  // The last 64 are resident. Use 8 of them: one poll makes two cohorts of 4.
  for (int i = 248; i < 256; i++) touch(live[i]);
  ASSERT_EQ(rt->kbe->stats().trace_polls, 1u);
  uint32_t a = rt->kbe->cohort_of(mapping(live[248]));
  uint32_t b = rt->kbe->cohort_of(mapping(live[252]));
  EXPECT_GE(a, alaska::kbe::dynamic_base);
  EXPECT_NE(a, b);
  for (int i = 248; i < 252; i++) EXPECT_EQ(rt->kbe->cohort_of(mapping(live[i])), a);
  for (int i = 252; i < 256; i++) EXPECT_EQ(rt->kbe->cohort_of(mapping(live[i])), b);
  expect_consistent();

  // Evict them with faults on old handles; then one fault brings a cohort back.
  for (int i = 0; i < 248 && rt->kbe->is_resident(mapping(live[248])); i++) touch(live[i]);
  ASSERT_TRUE(mapping(live[249])->fault_pending());
  EXPECT_FALSE(mapping(live[249])->access_traced());
  auto before = rt->kbe->stats();
  touch(live[248]);
  EXPECT_EQ(rt->kbe->stats().faults - before.faults, 1u);
  for (int i = 249; i < 252; i++) {
    EXPECT_FALSE(mapping(live[i])->fault_pending());
    EXPECT_TRUE(mapping(live[i])->access_traced());  // sampled again
  }
  expect_consistent();
}


TEST(KbeOff, NoServiceWithoutSpec) {
  alaska::Configuration config;
  config.kbe = "";
  alaska::Runtime rt(config);
  EXPECT_EQ(rt.kbe, nullptr);
}
