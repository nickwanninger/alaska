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
//       A fault on `hid` made its cohort resident. A strategy can regroup with
//       cohorts.move(hid, cid), which calls reassign(hid, cid).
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

}  // namespace alaska::kbe
