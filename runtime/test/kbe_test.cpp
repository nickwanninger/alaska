#include <gtest/gtest.h>
#include <alaska.h>
#include <string.h>
#include <vector>

#include <alaska/core/Runtime.hpp>
#include <alaska/core/ThreadCache.hpp>
#include <alaska/kbe/Service.hpp>

static bool parse(const char *spec, alaska::kbe::Config &c) {
  char err[128];
  return c.parse(spec, err, sizeof(err));
}

TEST(KbeConfig, Parse) {
  alaska::kbe::Config c;
  ASSERT_TRUE(parse("group=16,budget=100", c));
  EXPECT_EQ(c.group_hids, 16u);
  EXPECT_EQ(c.budget, 100u);
  ASSERT_TRUE(parse("budget=0", c));
  EXPECT_EQ(c.budget, 0u);
}

TEST(KbeConfig, Reject) {
  alaska::kbe::Config c;
  EXPECT_FALSE(parse("group=3", c));
  EXPECT_FALSE(parse("group=0", c));
  EXPECT_FALSE(parse("budget=x", c));
  EXPECT_FALSE(parse("budget", c));
  EXPECT_FALSE(parse("size=4", c));
}


// Groups of 4 handles, at most 2 resident.
class KbeTest : public ::testing::Test {
 public:
  static alaska::Configuration make_config(void) {
    alaska::Configuration config;
    config.kbe = "group=4,budget=2";
    return config;
  }

  void SetUp() override { tc = rt.new_threadcache(); }
  void TearDown() override { rt.del_threadcache(tc); }

  static alaska::Mapping *mapping(void *h) { return alaska::Mapping::from_handle(h); }
  uint64_t group(void *h) { return mapping(h)->handle_id() / 4; }

  // Each live handle is invalid if and only if its group is not resident.
  void expect_consistent(const std::vector<void *> &handles) {
    for (void *h : handles) {
      EXPECT_EQ(mapping(h)->fault_pending(), !rt.kbe->is_resident(mapping(h)))
          << "hid " << mapping(h)->handle_id();
    }
  }

  alaska::Runtime rt{make_config()};
  alaska::ThreadCache *tc;
};


TEST_F(KbeTest, Created) {
  ASSERT_NE(rt.kbe, nullptr);
  EXPECT_EQ(rt.kbe->config().group_hids, 4u);
  EXPECT_EQ(rt.kbe->config().budget, 2u);
}


TEST_F(KbeTest, AllocEvictsOldestGroup) {
  std::vector<void *> handles;
  for (int i = 0; i < 16; i++) handles.push_back(tc->halloc(16));

  EXPECT_LE(rt.kbe->resident_groups(), 2u);
  // The last allocation's group is resident, the first's is not.
  EXPECT_TRUE(rt.kbe->is_resident(mapping(handles.back())));
  EXPECT_FALSE(rt.kbe->is_resident(mapping(handles.front())));
  EXPECT_TRUE(mapping(handles.front())->fault_pending());
  expect_consistent(handles);

  auto s = rt.kbe->stats();
  EXPECT_EQ(s.faults, 0u);
  EXPECT_GT(s.evictions, 0u);
  EXPECT_EQ(s.alloc_fills, s.evictions + rt.kbe->resident_groups());

  for (void *h : handles) tc->hfree(h);
}


TEST_F(KbeTest, FaultMakesGroupResident) {
  std::vector<void *> handles;
  for (int i = 0; i < 16; i++) {
    handles.push_back(tc->halloc(16));
    *(long *)alaska::Mapping::translate(handles.back()) = i;
  }

  void *h = handles.front();
  ASSERT_TRUE(mapping(h)->fault_pending());
  uint64_t g = group(h);
  size_t in_group = 0;
  for (void *o : handles)
    if (group(o) == g) in_group++;

  // The fault returns the object (with the offset), and the data did not change.
  void *p = alaska::do_handle_fault_and_translate((uint64_t)h + 8);
  EXPECT_EQ(p, (void *)((uint64_t)alaska::Mapping::translate(h) + 8));
  EXPECT_EQ(*(long *)alaska::Mapping::translate(h), 0);

  EXPECT_TRUE(rt.kbe->is_resident(mapping(h)));
  for (void *o : handles)
    if (group(o) == g) EXPECT_FALSE(mapping(o)->fault_pending());
  expect_consistent(handles);

  auto s = rt.kbe->stats();
  EXPECT_EQ(s.faults, 1u);
  EXPECT_EQ(s.fault_handles, in_group);
  EXPECT_EQ(s.fault_bytes, in_group * alaska::ObjectHeader::from(mapping(h))->object_size());
  EXPECT_EQ(s.spurious_faults, 0u);

  for (int i = 0; i < 16; i++) EXPECT_EQ(*(long *)alaska::Mapping::translate(handles[i]), i);
  for (void *o : handles) tc->hfree(o);
}


TEST_F(KbeTest, EvictionSkipsFreeMappings) {
  std::vector<void *> handles;
  for (int i = 0; i < 16; i++) handles.push_back(tc->halloc(16));

  // Free a handle in the newest group, which is resident.
  void *freed = handles.back();
  auto *fm = mapping(freed);
  uint64_t g = group(freed);
  ASSERT_TRUE(rt.kbe->is_resident(fm));
  tc->hfree(freed);
  handles.pop_back();
  ASSERT_TRUE(fm->is_free());

  // Fault in two old groups. With a budget of 2, this evicts group g.
  std::vector<uint64_t> faulted;
  for (void *h : handles) {
    if (faulted.size() == 2) break;
    if (!mapping(h)->fault_pending()) continue;
    bool seen = false;
    for (uint64_t f : faulted) seen |= f == group(h);
    if (seen) continue;
    faulted.push_back(group(h));
    // The fault function is pure, so a call whose result is not used is removed.
    void *p = alaska::do_handle_fault_and_translate((uint64_t)h);
    EXPECT_EQ(p, alaska::Mapping::translate(h));
  }
  ASSERT_EQ(faulted.size(), 2u);
  ASSERT_FALSE(rt.kbe->is_resident(fm));

  // The free mapping did not change, and the other handles of g are invalid.
  EXPECT_TRUE(fm->is_free());
  for (void *h : handles)
    if (group(h) == g) EXPECT_TRUE(mapping(h)->fault_pending());
  expect_consistent(handles);

  // The free list still works: the next allocation can reuse fm.
  void *again = tc->halloc(16);
  ASSERT_NE(again, nullptr);
  EXPECT_FALSE(mapping(again)->fault_pending());
  EXPECT_TRUE(rt.kbe->is_resident(mapping(again)));
  handles.push_back(again);
  expect_consistent(handles);

  for (void *h : handles) tc->hfree(h);
}


TEST(KbeNoBudget, CountsResidentGroups) {
  alaska::Configuration config;
  config.kbe = "group=4,budget=0";
  alaska::Runtime rt(config);
  auto *tc = rt.new_threadcache();
  std::vector<void *> handles;
  for (int i = 0; i < 16; i++) handles.push_back(tc->halloc(16));
  // HIDs 1 to 16 are in groups 0 to 4, and nothing is evicted.
  EXPECT_EQ(rt.kbe->resident_groups(), 5u);
  auto s = rt.kbe->stats();
  EXPECT_EQ(s.resident_peak, 5u);
  EXPECT_EQ(s.evictions, 0u);
  for (void *h : handles) EXPECT_FALSE(alaska::Mapping::from_handle(h)->fault_pending());
  for (void *h : handles) tc->hfree(h);
  rt.del_threadcache(tc);
}


TEST(KbeOff, NoServiceWithoutSpec) {
  alaska::Configuration config;
  config.kbe = "";
  alaska::Runtime rt(config);
  EXPECT_EQ(rt.kbe, nullptr);
}
