#include <gtest/gtest.h>
#include <alaska.h>
#include <string.h>
#include <vector>

#include <alaska/core/Runtime.hpp>
#include <alaska/core/ThreadCache.hpp>
#include <alaska/handles/ObjectHeader.hpp>
#include <alaska/kbe/CohortTable.hpp>
#include <alaska/kbe/Service.hpp>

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
}

TEST(KbeStrategy, Make) {
  EXPECT_TRUE(strategy_ok("hid:64"));
  EXPECT_TRUE(strategy_ok("page:4096"));
  EXPECT_TRUE(strategy_ok("epoch:8"));
  EXPECT_TRUE(strategy_ok("cofault:16"));
  EXPECT_FALSE(strategy_ok("hid"));
  EXPECT_FALSE(strategy_ok("hid:0"));
  EXPECT_FALSE(strategy_ok("hid:x"));
  EXPECT_FALSE(strategy_ok("page:100"));
  EXPECT_FALSE(strategy_ok("hid:3"));
  EXPECT_FALSE(strategy_ok("lru:4"));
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


TEST(KbeOff, NoServiceWithoutSpec) {
  alaska::Configuration config;
  config.kbe = "";
  alaska::Runtime rt(config);
  EXPECT_EQ(rt.kbe, nullptr);
}
