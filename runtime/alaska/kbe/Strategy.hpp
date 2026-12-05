/*
 * This file is part of the Alaska Handle-Based Memory Management System
 *
 * Copyright (c) 2026, Nick Wanninger <ncw@u.northwestern.edu>
 * Copyright (c) 2026, The Constellation Project
 * All rights reserved.
 *
 * This is free software.  You are permitted to use, redistribute,
 * and modify it as specified in the file "LICENSE".
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <alaska/alaska.hpp>
#include <alaska/handles/HandleTable.hpp>
#include <alaska/handles/ObjectHeader.hpp>
#include <alaska/heaps/SizeClass.hpp>
#include <sys/mman.h>
#include <alaska/kbe/CohortTable.hpp>
#include <ck/ring.h>

// Cohort strategies for the handle fault emulation (Service.hpp).
//
// A strategy decides which handles are in one cohort. The service owns the
// residency of cohorts, the byte budget and the eviction. The service is a
// template over the strategy, so a strategy is a class with these members
// (no virtual functions):
//
//   const char *name() const;
//       The spec, for example "hid:64".
//   uint32_t on_alloc(uint64_t hid, void *object, size_t size);
//       A new handle: return its cohort.
//   void on_free(uint64_t hid);
//       `hid` is about to be freed.
//   uint32_t cohort_of(uint64_t hid) const;
//       The cohort of a live handle.
//   template <typename Fn> void for_each_handle_in_cohort(uint32_t cid, Fn fn) const;
//       Call fn(hid) for each live handle in cohort `cid`. The core of a
//       strategy: membership can be a side table (CohortTable) or implicit,
//       for example a range of HIDs or the objects of one page.
//   template <typename G> void on_fault(uint64_t hid, G &cohorts);
//       A fault on `hid`, whose cohort is not resident. The strategy can
//       regroup with cohorts.move(hid, cid), which calls reassign(hid, cid).
//       A handle that moves to a resident cohort becomes valid; to build a new
//       cohort, call cohorts.open(cid) first. Then the service makes the
//       cohort of `hid` resident.
//   template <typename G> void on_touch(uint64_t hid, G &cohorts);
//       measure=1 only: the first use of `hid`, a prefetched handle. The
//       strategy can regroup; moves between resident cohorts keep handles valid.
//   template <typename G> void on_trace(const uint64_t *hids, size_t n, G &cohorts);
//       trace=K only: a poll of the trace queue. `hids` are the refills of
//       sampled handles, oldest first; an entry can be freed or evicted since.
//       The strategy can regroup as in on_touch.
//   void on_evict(uint32_t cid);
//       The service evicted cohort `cid`.
//   void reassign(uint64_t hid, uint32_t cid);
//       Only for strategies that call cohorts.move.
//
// StrategyBase has the defaults. Cohort IDs are 1 to CohortTable::max_cohorts - 1.
// Static IDs (from a HID or an address) are below dynamic_base; cohorts made at
// run time use IDs from dynamic_base up.
//
// To add a strategy: write the class here, then add its name to try_create in
// Service.cpp.
namespace alaska::kbe {

  constexpr uint32_t dynamic_base = CohortTable::max_cohorts / 2;

  [[noreturn]] inline void cohort_overflow(const char *name, uint64_t cid) {
    fprintf(stderr, "alaska kbe: strategy %s made cohort %lu, over its limit\n", name, cid);
    abort();
  }


  struct StrategyBase {
    void on_free(uint64_t) {}
    template <typename G>
    void on_fault(uint64_t, G &) {}
    template <typename G>
    void on_touch(uint64_t, G &) {}
    template <typename G>
    void on_trace(const uint64_t *, size_t, G &) {}
    void on_evict(uint32_t) {}
  };


  // hid:N - N consecutive HIDs per cohort (N a power of two, at most one slab).
  // Membership is implicit: no side table. HIDs are given out in allocation
  // order, but a freed HID is used again.
  class HidStrategy final : public StrategyBase {
   public:
    explicit HidStrategy(uint64_t n) {
      m_n = n;
      snprintf(m_name, sizeof(m_name), "hid:%lu", n);
    }
    const char *name(void) const { return m_name; }
    uint32_t cohort_of(uint64_t hid) const {
      uint64_t cid = hid / m_n + 1;
      if (cid >= dynamic_base) cohort_overflow(m_name, cid);
      return (uint32_t)cid;
    }
    uint32_t on_alloc(uint64_t hid, void *, size_t) { return cohort_of(hid); }

    template <typename Fn>
    void for_each_handle_in_cohort(uint32_t cid, Fn fn) const {
      // The cohort is inside one slab, and a slab is mapped if any of its handles exists.
      uint64_t first = (cid - 1) * m_n;
      for (uint64_t hid = first; hid < first + m_n; hid++) {
        auto *m = alaska::Mapping::from_handle_id(hid);
        // The first entry of a slab holds the slab pointer, not an object.
        if ((uintptr_t)m % alaska::HandleTable::slab_size == 0) continue;
        if (m->is_free()) continue;
        fn(hid);
      }
    }

   private:
    uint64_t m_n;
    char m_name[32];
  };


  // A strategy whose membership is in a CohortTable.
  class TableStrategy : public StrategyBase {
   public:
    uint32_t cohort_of(uint64_t hid) const { return m_table.cohort_of(hid); }
    void on_free(uint64_t hid) { m_table.remove(hid); }
    void reassign(uint64_t hid, uint32_t cid) { m_table.insert(hid, cid); }
    template <typename Fn>
    void for_each_handle_in_cohort(uint32_t cid, Fn fn) const {
      m_table.for_each_member(cid, fn);
    }

   protected:
    CohortTable m_table;
  };


  // page:B - the objects in one B-byte block of the heap. The closest analog
  // of OS paging. Objects do not move, so the cohort of a handle is fixed.
  class PageStrategy final : public TableStrategy {
   public:
    PageStrategy(uint64_t bytes, uintptr_t heap_base)
        : m_heap_base(heap_base) {
      m_shift = __builtin_ctzl(bytes);
      snprintf(m_name, sizeof(m_name), "page:%lu", bytes);
    }
    const char *name(void) const { return m_name; }
    uint32_t on_alloc(uint64_t hid, void *object, size_t) {
      uint64_t cid = (((uintptr_t)object - m_heap_base) >> m_shift) + 1;
      if (cid >= dynamic_base) cohort_overflow(m_name, cid);
      m_table.insert(hid, (uint32_t)cid);
      return (uint32_t)cid;
    }

   private:
    uintptr_t m_heap_base;
    uint64_t m_shift;
    char m_name[32];
  };


  // epoch:N - N consecutive allocations per cohort. Unlike hid:N, a reused HID
  // joins the cohort of its new allocation.
  class EpochStrategy final : public TableStrategy {
   public:
    explicit EpochStrategy(uint64_t n) {
      m_n = n;
      snprintf(m_name, sizeof(m_name), "epoch:%lu", n);
    }
    const char *name(void) const { return m_name; }
    uint32_t on_alloc(uint64_t hid, void *, size_t) {
      uint64_t cid = m_count++ / m_n + 1;
      if (cid >= dynamic_base) cohort_overflow(m_name, cid);
      m_table.insert(hid, (uint32_t)cid);
      return (uint32_t)cid;
    }

   private:
    uint64_t m_n;
    uint64_t m_count = 0;
    char m_name[32];
  };


  // cofault:N - learn cohorts from the order of faults. Each new handle starts
  // in its own cohort. When such a handle faults, it moves into the current
  // cluster, a cohort of the handles that faulted just before it. A new
  // cluster starts when the current one has N members or is not resident. A
  // handle in a cluster stays there, so a learned cluster is not broken up.
  // The idea: handles that fault together are used together, so they should
  // come back with one fault.
  class CofaultStrategy final : public TableStrategy {
   public:
    explicit CofaultStrategy(uint64_t n) {
      m_n = n;
      snprintf(m_name, sizeof(m_name), "cofault:%lu", n);
    }
    const char *name(void) const { return m_name; }
    uint32_t on_alloc(uint64_t hid, void *, size_t) {
      uint64_t cid = hid + 1;
      if (cid >= dynamic_base) cohort_overflow(m_name, cid);
      m_table.insert(hid, (uint32_t)cid);
      return (uint32_t)cid;
    }
    template <typename G>
    void on_fault(uint64_t hid, G &cohorts) {
      if (m_table.cohort_of(hid) >= dynamic_base) return;  // already in a cluster
      if (m_cluster == CohortTable::none || m_table.members(m_cluster) >= m_n ||
          !cohorts.is_resident(m_cluster)) {
        if (m_next >= CohortTable::max_cohorts) cohort_overflow(m_name, m_next);
        m_cluster = (uint32_t)m_next++;
      }
      cohorts.move(hid, m_cluster);
    }

   private:
    uint64_t m_n;
    uint32_t m_cluster = CohortTable::none;
    uint64_t m_next = dynamic_base;
    char m_name[32];
  };


  template <typename T>
  inline T *map_array(uint64_t n) {
    void *p = mmap(nullptr, n * sizeof(T), PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) {
      perror("alaska kbe: strategy mmap");
      abort();
    }
    return (T *)p;
  }


  // The pointer walk of the reachability strategies. It reads each 8-byte
  // word of an object and takes the live handles in it (a conservative walk).
  // Memory is fixed at construction.
  class ReachWalker {
   public:
    // Visit at most `limit` objects in one walk.
    explicit ReachWalker(uint64_t limit) {
      m_limit = limit;
      // DFS pushes before it checks for a visit, so its stack can hold more.
      m_capacity = 2 * limit;
      m_slots = 1;
      while (m_slots < 2 * m_capacity) m_slots <<= 1;
      m_work = map_array<uint32_t>(m_capacity);
      m_seen = map_array<uint64_t>(m_slots);
    }
    ~ReachWalker() {
      munmap(m_work, m_capacity * sizeof(uint32_t));
      munmap(m_seen, m_slots * sizeof(uint64_t));
    }
    ReachWalker(const ReachWalker &) = delete;
    ReachWalker &operator=(const ReachWalker &) = delete;

    // Call fn(o) for each live handle o (a member of `table`) in the object
    // of `h`, in word order.
    template <typename Fn>
    static void for_each_pointer(const CohortTable &table, uint64_t h, Fn fn) {
      auto *m = alaska::Mapping::from_handle_id(h);
      alaska::ObjectHeader::from(m)->walk([&](alaska::Mapping *om, alaska::ObjectHeader *) {
        uint64_t o = om->handle_id();
        if (o != 0 && o < CohortTable::max_hids && table.cohort_of(o) != CohortTable::none) fn(o);
      });
    }

    // Walk from `start`, breadth first or depth first (the first pointer word
    // of an object first). Call take(h) for each handle reached, `start`
    // first; take returns true if it took h. Stop after `max` takes or
    // `limit` visits.
    template <bool DFS, typename Take>
    void walk(const CohortTable &table, uint64_t start, uint64_t max, Take take) {
      m_epoch++;
      uint64_t taken = 0;
      if (!DFS) {
        // A queue; a handle is marked when it is queued.
        uint64_t len = 0;
        see(start);
        m_work[len++] = (uint32_t)start;
        for (uint64_t i = 0; i < len && i < m_limit && taken < max; i++) {
          uint64_t h = m_work[i];
          taken += take(h);
          for_each_pointer(table, h, [&](uint64_t o) {
            if (len < m_capacity && see(o)) m_work[len++] = (uint32_t)o;
          });
        }
      } else {
        // A stack; a handle is marked when it is popped. The pointers of an
        // object are pushed in reverse, so its first pointer is next.
        uint64_t top = 0, visited = 0;
        m_work[top++] = (uint32_t)start;
        while (top > 0 && taken < max && visited < m_limit) {
          uint64_t h = m_work[--top];
          if (!see(h)) continue;
          visited++;
          taken += take(h);
          uint64_t base = top;
          for_each_pointer(table, h, [&](uint64_t o) {
            if (top < m_capacity) m_work[top++] = (uint32_t)o;
          });
          for (uint64_t i = base, j = top; i + 1 < j; i++, j--) {
            uint32_t t = m_work[i];
            m_work[i] = m_work[j - 1];
            m_work[j - 1] = t;
          }
        }
      }
    }

   private:
    // Mark `hid` as seen in this walk. Returns false if it was seen. An entry
    // is (epoch << 32 | hid), so a new walk needs no clear.
    bool see(uint64_t hid) {
      uint64_t key = ((uint64_t)m_epoch << 32) | hid;
      for (uint64_t i = (hid * 0x9e3779b97f4a7c15UL) >> 20;; i++) {
        uint64_t &slot = m_seen[i & (m_slots - 1)];
        if (slot == key) return false;
        if ((slot >> 32) != m_epoch) {
          slot = key;
          return true;
        }
      }
    }

    uint64_t m_limit, m_capacity, m_slots;
    uint32_t *m_work;
    uint64_t *m_seen;
    uint32_t m_epoch = 0;
  };


  // A strategy whose cohorts are made at run time, with IDs from dynamic_base
  // up. The ID of a cohort that is empty when it is evicted is used again.
  class DynamicStrategy : public TableStrategy {
   public:
    DynamicStrategy(void)
        : m_free(CohortTable::max_cohorts - dynamic_base) {}
    void on_evict(uint32_t cid) {
      if (cid >= dynamic_base && m_table.members(cid) == 0) m_free.push(cid);
    }

   protected:
    uint32_t new_cohort(const char *name) {
      if (!m_free.is_empty()) return m_free.pop();
      if (m_next >= CohortTable::max_cohorts) cohort_overflow(name, m_next);
      return (uint32_t)m_next++;
    }
    uint64_t m_next = dynamic_base;
    ck::ring<uint32_t> m_free;  // empty, evicted cohorts
  };


  // bfs:N, dfs:N, bfs-all:N and dfs-all:N - cohorts from pointer reachability.
  // Each new handle starts alone. A fault makes a new cohort: the faulting
  // handle and the handles reachable from it through pointers in objects
  // (ReachWalker), up to N members. bfs visits objects breadth first; dfs
  // visits them depth first. No pointer has more weight than another: which
  // pointers matter depends on the application. In bfs and dfs, only handles
  // that are not resident join, as they come back with this fault; the walk
  // goes through resident objects to reach the ones behind them. In the -all
  // forms, each reachable handle joins, resident or not, so a cohort does not
  // depend on what was evicted at the time of the fault. The walk visits up to
  // 4N objects. The members leave their old cohorts, so cohorts are made again
  // at each fault, and old ones shrink and go away.
  template <bool DFS, bool ALL>
  class ReachStrategy final : public DynamicStrategy {
   public:
    explicit ReachStrategy(uint64_t n)
        : m_walker(4 * n) {
      m_n = n;
      snprintf(m_name, sizeof(m_name), "%s%s:%lu", DFS ? "dfs" : "bfs", ALL ? "-all" : "", n);
    }
    const char *name(void) const { return m_name; }
    uint32_t on_alloc(uint64_t hid, void *, size_t) {
      uint64_t cid = hid + 1;
      if (cid >= dynamic_base) cohort_overflow(m_name, cid);
      m_table.insert(hid, (uint32_t)cid);
      return (uint32_t)cid;
    }

    template <typename G>
    void on_fault(uint64_t hid, G &cohorts) {
      uint32_t cid = new_cohort(m_name);
      cohorts.open(cid);
      m_walker.walk<DFS>(m_table, hid, m_n, [&](uint64_t h) {
        if (!ALL && h != hid && cohorts.is_resident(m_table.cohort_of(h))) return false;
        cohorts.move(h, cid);
        return true;
      });
    }

   private:
    ReachWalker m_walker;
    uint64_t m_n;
    char m_name[32];
  };


  // gen:N:A - generational cohorts. A new handle joins a nursery cohort of N
  // consecutive allocations (as epoch:N). An object is mature when it is at
  // least A allocations old. A fault on a mature object makes a new cohort
  // from reachability (as bfs:N), but only mature objects that are not
  // resident join; young objects stay in their nursery cohort. A fault on a
  // young object brings its nursery cohort back as it is. The idea: most
  // objects die young, so only the survivors deserve careful cohorts.
  class GenStrategy final : public DynamicStrategy {
   public:
    GenStrategy(uint64_t n, uint64_t age)
        : m_walker(4 * n) {
      m_n = n;
      m_age = age;
      m_born = map_array<uint64_t>(CohortTable::max_hids);
      snprintf(m_name, sizeof(m_name), "gen:%lu:%lu", n, age);
    }
    ~GenStrategy() { munmap(m_born, CohortTable::max_hids * sizeof(uint64_t)); }
    GenStrategy(const GenStrategy &) = delete;
    GenStrategy &operator=(const GenStrategy &) = delete;

    const char *name(void) const { return m_name; }
    uint32_t on_alloc(uint64_t hid, void *, size_t) {
      uint64_t cid = m_count / m_n + 1;
      if (cid >= dynamic_base) cohort_overflow(m_name, cid);
      m_born[hid] = m_count++;
      m_table.insert(hid, (uint32_t)cid);
      return (uint32_t)cid;
    }

    template <typename G>
    void on_fault(uint64_t hid, G &cohorts) {
      if (!mature(hid)) return;
      uint32_t cid = new_cohort(m_name);
      cohorts.open(cid);
      m_walker.walk<false>(m_table, hid, m_n, [&](uint64_t h) {
        if (h != hid && (!mature(h) || cohorts.is_resident(m_table.cohort_of(h)))) return false;
        cohorts.move(h, cid);
        return true;
      });
    }

   private:
    bool mature(uint64_t hid) const { return m_count - m_born[hid] >= m_age; }

    ReachWalker m_walker;
    uint64_t m_n, m_age;
    uint64_t m_count = 0;  // allocations so far
    uint64_t *m_born;      // per HID: the allocation count at its allocation
    char m_name[48];
  };


  // edge:N - cohorts from the pointers that the program follows. It learns
  // from the order of faults and first touches (so it needs measure=1). If one
  // of the last 4 handles touched holds a pointer to the handle touched now,
  // the program followed that edge, and the new handle joins the cohort of
  // the old one (up to N members). Each new handle starts alone; a handle in
  // a learned cohort stays there.
  class EdgeStrategy final : public DynamicStrategy {
   public:
    static constexpr int window = 4;

    explicit EdgeStrategy(uint64_t n) {
      m_n = n;
      snprintf(m_name, sizeof(m_name), "edge:%lu", n);
    }
    const char *name(void) const { return m_name; }
    uint32_t on_alloc(uint64_t hid, void *, size_t) {
      uint64_t cid = hid + 1;
      if (cid >= dynamic_base) cohort_overflow(m_name, cid);
      m_table.insert(hid, (uint32_t)cid);
      return (uint32_t)cid;
    }

    template <typename G>
    void on_fault(uint64_t hid, G &cohorts) {
      touched(hid, cohorts);
    }
    template <typename G>
    void on_touch(uint64_t hid, G &cohorts) {
      touched(hid, cohorts);
    }

   private:
    template <typename G>
    void touched(uint64_t hid, G &cohorts) {
      if (m_table.cohort_of(hid) < dynamic_base) {
        for (int i = 0; i < window; i++) {
          uint64_t prev = m_recent[(m_head + window - 1 - i) % window];
          if (prev == 0 || prev == hid || m_table.cohort_of(prev) == CohortTable::none) continue;
          if (!points_to(prev, hid)) continue;
          // The program followed prev -> hid.
          uint32_t pc = m_table.cohort_of(prev);
          if (!cohorts.is_resident(pc)) break;
          if (pc < dynamic_base) {
            pc = new_cohort(m_name);
            cohorts.open(pc);
            cohorts.move(prev, pc);
          }
          if (m_table.members(pc) < m_n) cohorts.move(hid, pc);
          break;
        }
      }
      m_recent[m_head] = hid;
      m_head = (m_head + 1) % window;
    }

    bool points_to(uint64_t from, uint64_t to) const {
      bool found = false;
      ReachWalker::for_each_pointer(m_table, from, [&](uint64_t o) { found |= o == to; });
      return found;
    }

    uint64_t m_n;
    uint64_t m_recent[window] = {0, 0, 0, 0};
    int m_head = 0;
    char m_name[32];
  };


  // sizeclass:N - N consecutive allocations of one size class per cohort.
  // The idea: objects of one size class are often of one type, and a program
  // uses objects of one type together.
  class SizeClassStrategy final : public TableStrategy {
   public:
    explicit SizeClassStrategy(uint64_t n) {
      m_n = n;
      snprintf(m_name, sizeof(m_name), "sizeclass:%lu", n);
    }
    const char *name(void) const { return m_name; }
    uint32_t on_alloc(uint64_t hid, void *, size_t size) {
      uint64_t cls = alaska::size_to_class(size);
      if (cls >= alaska::num_size_classes) cls = alaska::num_size_classes - 1;
      if (m_cid[cls] == CohortTable::none || m_count[cls] >= m_n) {
        if (m_next >= dynamic_base) cohort_overflow(m_name, m_next);
        m_cid[cls] = (uint32_t)m_next++;
        m_count[cls] = 0;
      }
      m_count[cls]++;
      m_table.insert(hid, m_cid[cls]);
      return m_cid[cls];
    }

   private:
    uint64_t m_n;
    uint32_t m_cid[alaska::num_size_classes] = {};
    uint64_t m_count[alaska::num_size_classes] = {};
    uint64_t m_next = 1;
    char m_name[32];
  };


  // The allocation site: a hash of the first `depth` return addresses outside
  // the alaska runtime (Site.cpp). If the runtime is linked into the program,
  // nothing is outside it, and each allocation has the same site.
  uint64_t allocation_site(int depth);

  // site:N - N consecutive allocations from one site per cohort. The site is
  // the first 3 call stack frames outside the runtime, so a wrapper such as
  // Redis's zmalloc does not hide the caller. The idea: where an object is
  // made predicts what it is used with. Slow: one stack walk per allocation.
  class SiteStrategy final : public TableStrategy {
   public:
    static constexpr int depth = 3;
    static constexpr uint64_t slots = 1UL << 16;

    explicit SiteStrategy(uint64_t n) {
      m_n = n;
      m_sites = map_array<Site>(slots);
      allocation_site(depth);  // load the unwinder now, not in the first allocation
      snprintf(m_name, sizeof(m_name), "site:%lu", n);
    }
    ~SiteStrategy() { munmap(m_sites, slots * sizeof(Site)); }
    SiteStrategy(const SiteStrategy &) = delete;
    SiteStrategy &operator=(const SiteStrategy &) = delete;

    const char *name(void) const { return m_name; }
    uint32_t on_alloc(uint64_t hid, void *, size_t) {
      uint64_t key = allocation_site(depth) | 1;  // 0 marks a free slot
      Site *site = nullptr;
      for (uint64_t i = key * 0x9e3779b97f4a7c15UL >> 40, probes = 0; probes < slots; i++, probes++) {
        Site &s = m_sites[i & (slots - 1)];
        if (s.key == key || s.key == 0) {
          s.key = key;
          site = &s;
          break;
        }
      }
      if (site == nullptr) {
        fprintf(stderr, "alaska kbe: %s has more than %lu allocation sites\n", m_name, slots);
        abort();
      }
      if (site->cid == CohortTable::none || site->count >= m_n) {
        if (m_next >= dynamic_base) cohort_overflow(m_name, m_next);
        site->cid = (uint32_t)m_next++;
        site->count = 0;
      }
      site->count++;
      m_table.insert(hid, site->cid);
      return site->cid;
    }

   private:
    struct Site {
      uint64_t key;
      uint32_t cid;
      uint32_t count;
    };
    uint64_t m_n;
    Site *m_sites;
    uint64_t m_next = 1;
    char m_name[32];
  };



  // trace:N - cohorts from the sampling trace (trace=K). Each new handle
  // starts alone. At each poll, the sampled handles that the program used
  // since the last poll (in refill order) join new cohorts: the first N
  // distinct handles make one cohort, the next N the next, and so on. Only
  // resident handles join, so a poll does not make a handle valid. A handle
  // leaves its old cohort, so a cohort holds the objects of one window of
  // use. The idea: objects that the program uses close in time are used
  // together again.
  class TraceStrategy final : public DynamicStrategy {
   public:
    explicit TraceStrategy(uint64_t n) {
      m_n = n;
      snprintf(m_name, sizeof(m_name), "trace:%lu", n);
    }
    const char *name(void) const { return m_name; }
    uint32_t on_alloc(uint64_t hid, void *, size_t) {
      uint64_t cid = hid + 1;
      if (cid >= dynamic_base) cohort_overflow(m_name, cid);
      m_table.insert(hid, (uint32_t)cid);
      return (uint32_t)cid;
    }

    template <typename G>
    void on_trace(const uint64_t *hids, size_t n, G &cohorts) {
      uint32_t cid = CohortTable::none;
      uint64_t count = 0;
      for (size_t i = 0; i < n; i++) {
        uint32_t old = m_table.cohort_of(hids[i]);
        if (old == CohortTable::none || !cohorts.is_resident(old)) continue;
        if (old == cid) continue;  // already in this window's cohort
        if (cid == CohortTable::none || count == m_n) {
          cid = new_cohort(m_name);
          cohorts.open(cid);
          count = 0;
        }
        cohorts.move(hids[i], cid);
        count++;
      }
    }

   private:
    uint64_t m_n;
    char m_name[32];
  };

}  // namespace alaska::kbe
