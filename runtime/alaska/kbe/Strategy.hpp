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
#include <sys/mman.h>
#include <alaska/kbe/CohortTable.hpp>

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


  // bfs:N, dfs:N, bfs-all:N and dfs-all:N - cohorts from pointer reachability. Each new handle
  // starts alone. A fault makes a new cohort: the faulting handle and the
  // handles reachable from it through pointers in objects (a conservative walk
  // of each 8-byte word), up to N members. bfs visits objects breadth first;
  // dfs visits them depth first, the first pointer word of an object first.
  // No pointer has more weight than another: which pointers matter depends on
  // the application. In bfs and dfs, only handles that are not resident join,
  // as they come back with this fault; the walk goes through resident objects
  // to reach the ones behind them. In the -all forms, each reachable handle
  // joins, resident or not, so a cohort does not depend on what was evicted
  // at the time of the fault. The walk visits up to 4N objects. The members
  // leave their old cohorts, so cohorts are made again at each fault, and old
  // ones shrink and go away. Slow: each fault walks up to 4N objects.
  template <bool DFS, bool ALL>
  class ReachStrategy final : public TableStrategy {
   public:
    explicit ReachStrategy(uint64_t n) {
      m_n = n;
      m_limit = 4 * n;
      // DFS pushes before it checks for a visit, so its stack can hold more.
      m_capacity = DFS ? 8 * n : m_limit;
      m_slots = 1;
      while (m_slots < 2 * m_limit) m_slots <<= 1;
      m_work = map<uint32_t>(m_capacity);
      m_seen = map<uint64_t>(m_slots);
      snprintf(m_name, sizeof(m_name), "%s%s:%lu", DFS ? "dfs" : "bfs", ALL ? "-all" : "", n);
    }
    ~ReachStrategy() {
      munmap(m_work, m_capacity * sizeof(uint32_t));
      munmap(m_seen, m_slots * sizeof(uint64_t));
    }
    ReachStrategy(const ReachStrategy &) = delete;
    ReachStrategy &operator=(const ReachStrategy &) = delete;

    const char *name(void) const { return m_name; }
    uint32_t on_alloc(uint64_t hid, void *, size_t) {
      uint64_t cid = hid + 1;
      if (cid >= dynamic_base) cohort_overflow(m_name, cid);
      m_table.insert(hid, (uint32_t)cid);
      return (uint32_t)cid;
    }

    template <typename G>
    void on_fault(uint64_t hid, G &cohorts) {
      if (m_next >= CohortTable::max_cohorts) cohort_overflow(m_name, m_next);
      uint32_t cid = (uint32_t)m_next++;
      cohorts.open(cid);
      m_epoch++;
      uint64_t members = 0;

      // Visit `h`: it joins if it is the faulting handle, if it is not
      // resident, or always in the -all forms.
      auto visit = [&](uint64_t h) {
        if (ALL || h == hid || !cohorts.is_resident(m_table.cohort_of(h))) {
          cohorts.move(h, cid);
          members++;
        }
      };

      if (!DFS) {
        // A queue in m_work; a handle is marked when it is queued.
        uint64_t len = 0;
        see(hid);
        m_work[len++] = (uint32_t)hid;
        for (uint64_t i = 0; i < len && members < m_n; i++) {
          uint64_t h = m_work[i];
          visit(h);
          for_each_pointer(h, [&](uint64_t o) {
            if (len < m_capacity && see(o)) m_work[len++] = (uint32_t)o;
          });
        }
      } else {
        // A stack in m_work; a handle is marked when it is popped. The children
        // of an object are pushed in reverse, so its first pointer is next.
        uint64_t top = 0, visited = 0;
        m_work[top++] = (uint32_t)hid;
        while (top > 0 && members < m_n && visited < m_limit) {
          uint64_t h = m_work[--top];
          if (!see(h)) continue;
          visited++;
          visit(h);
          uint64_t base = top;
          for_each_pointer(h, [&](uint64_t o) {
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
    template <typename T>
    static T *map(uint64_t n) {
      void *p = mmap(nullptr, n * sizeof(T), PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
      if (p == MAP_FAILED) {
        perror("alaska kbe: reach mmap");
        abort();
      }
      return (T *)p;
    }

    // Call fn(hid) for each live handle in the object of `h`, in word order.
    template <typename Fn>
    void for_each_pointer(uint64_t h, Fn fn) {
      auto *m = alaska::Mapping::from_handle_id(h);
      alaska::ObjectHeader::from(m)->walk([&](alaska::Mapping *om, alaska::ObjectHeader *) {
        uint64_t o = om->handle_id();
        if (o != 0 && o < CohortTable::max_hids && m_table.cohort_of(o) != CohortTable::none) fn(o);
      });
    }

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

    uint64_t m_n, m_limit, m_capacity, m_slots;
    uint32_t *m_work;
    uint64_t *m_seen;
    uint32_t m_epoch = 0;
    uint64_t m_next = dynamic_base;
    char m_name[32];
  };

}  // namespace alaska::kbe
