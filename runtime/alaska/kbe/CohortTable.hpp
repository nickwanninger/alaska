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

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>

namespace alaska::kbe {

  // A side table of cohort membership: a map from HID to cohort ID (cid), and a
  // list of the members of each cohort. Strategies that cannot compute the
  // members of a cohort use it. Cohort 0 means "no cohort". The arrays are
  // mapped once and backed lazily, so nothing allocates after construction.
  // Not thread safe: the service holds its lock.
  class CohortTable {
   public:
    static constexpr uint32_t none = 0;
    static constexpr uint64_t max_hids = 1UL << 28;
    static constexpr uint64_t max_cohorts = 1UL << 26;

    CohortTable(void) {
      m_cid = map<uint32_t>(max_hids);
      m_next = map<uint32_t>(max_hids);
      m_prev = map<uint32_t>(max_hids);
      m_head = map<uint32_t>(max_cohorts);
      m_count = map<uint32_t>(max_cohorts);
    }

    ~CohortTable(void) {
      unmap(m_cid, max_hids);
      unmap(m_next, max_hids);
      unmap(m_prev, max_hids);
      unmap(m_head, max_cohorts);
      unmap(m_count, max_cohorts);
    }

    CohortTable(const CohortTable &) = delete;
    CohortTable &operator=(const CohortTable &) = delete;

    uint32_t cohort_of(uint64_t hid) const { return m_cid[check_hid(hid)]; }
    uint32_t members(uint32_t cid) const { return m_count[cid]; }

    // Add `hid` to cohort `cid`. If `hid` is in a cohort, it leaves that cohort first.
    void insert(uint64_t hid, uint32_t cid) {
      remove(hid);
      check_gid(cid);
      uint32_t h = m_head[cid];
      m_cid[hid] = cid;
      m_prev[hid] = 0;
      m_next[hid] = h;
      if (h) m_prev[h] = (uint32_t)hid;
      m_head[cid] = (uint32_t)hid;
      m_count[cid]++;
    }

    // Remove `hid` from its cohort. Returns the old cohort, or none.
    uint32_t remove(uint64_t hid) {
      uint32_t cid = m_cid[check_hid(hid)];
      if (cid == none) return none;
      uint32_t p = m_prev[hid], n = m_next[hid];
      if (p) m_next[p] = n;
      else m_head[cid] = n;
      if (n) m_prev[n] = p;
      m_cid[hid] = none;
      m_count[cid]--;
      return cid;
    }

    // Call fn(hid) for each member of `cid`. fn must not change the membership.
    template <typename Fn>
    void for_each_member(uint32_t cid, Fn fn) const {
      for (uint32_t hid = m_head[cid]; hid != 0; hid = m_next[hid]) fn((uint64_t)hid);
    }

   private:
    template <typename T>
    static T *map(uint64_t n) {
      void *p = mmap(nullptr, n * sizeof(T), PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
      if (p == MAP_FAILED) {
        perror("alaska kbe: CohortTable mmap");
        abort();
      }
      return (T *)p;
    }

    template <typename T>
    static void unmap(T *p, uint64_t n) {
      munmap(p, n * sizeof(T));
    }

    static uint64_t check_hid(uint64_t hid) {
      // HID 0 is the slab pointer of the first slab, never an object, so 0 can end a list.
      if (hid == 0 || hid >= max_hids) {
        fprintf(stderr, "alaska kbe: HID %lu is outside 1..%lu\n", hid, max_hids - 1);
        abort();
      }
      return hid;
    }

    static void check_gid(uint32_t cid) {
      if (cid == none || cid >= max_cohorts) {
        fprintf(stderr, "alaska kbe: cohort %u is outside 1..%lu\n", cid, max_cohorts - 1);
        abort();
      }
    }

    uint32_t *m_cid, *m_next, *m_prev;  // per HID
    uint32_t *m_head, *m_count;         // per cohort
  };

}  // namespace alaska::kbe
