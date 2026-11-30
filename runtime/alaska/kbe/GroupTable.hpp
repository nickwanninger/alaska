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

  // A side table of group membership: a map from HID to group ID (gid), and a
  // list of the members of each group. Strategies that cannot compute the
  // members of a group use it. Group 0 means "no group". The arrays are
  // mapped once and backed lazily, so nothing allocates after construction.
  // Not thread safe: the service holds its lock.
  class GroupTable {
   public:
    static constexpr uint32_t none = 0;
    static constexpr uint64_t max_hids = 1UL << 28;
    static constexpr uint64_t max_groups = 1UL << 26;

    GroupTable(void) {
      m_gid = map<uint32_t>(max_hids);
      m_next = map<uint32_t>(max_hids);
      m_prev = map<uint32_t>(max_hids);
      m_head = map<uint32_t>(max_groups);
      m_count = map<uint32_t>(max_groups);
    }

    ~GroupTable(void) {
      unmap(m_gid, max_hids);
      unmap(m_next, max_hids);
      unmap(m_prev, max_hids);
      unmap(m_head, max_groups);
      unmap(m_count, max_groups);
    }

    GroupTable(const GroupTable &) = delete;
    GroupTable &operator=(const GroupTable &) = delete;

    uint32_t group_of(uint64_t hid) const { return m_gid[check_hid(hid)]; }
    uint32_t members(uint32_t gid) const { return m_count[gid]; }

    // Add `hid` to group `gid`. If `hid` is in a group, it leaves that group first.
    void insert(uint64_t hid, uint32_t gid) {
      remove(hid);
      check_gid(gid);
      uint32_t h = m_head[gid];
      m_gid[hid] = gid;
      m_prev[hid] = 0;
      m_next[hid] = h;
      if (h) m_prev[h] = (uint32_t)hid;
      m_head[gid] = (uint32_t)hid;
      m_count[gid]++;
    }

    // Remove `hid` from its group. Returns the old group, or none.
    uint32_t remove(uint64_t hid) {
      uint32_t gid = m_gid[check_hid(hid)];
      if (gid == none) return none;
      uint32_t p = m_prev[hid], n = m_next[hid];
      if (p) m_next[p] = n;
      else m_head[gid] = n;
      if (n) m_prev[n] = p;
      m_gid[hid] = none;
      m_count[gid]--;
      return gid;
    }

    // Call fn(hid) for each member of `gid`. fn must not change the membership.
    template <typename Fn>
    void for_each_member(uint32_t gid, Fn fn) const {
      for (uint32_t hid = m_head[gid]; hid != 0; hid = m_next[hid]) fn((uint64_t)hid);
    }

   private:
    template <typename T>
    static T *map(uint64_t n) {
      void *p = mmap(nullptr, n * sizeof(T), PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
      if (p == MAP_FAILED) {
        perror("alaska kbe: GroupTable mmap");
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

    static void check_gid(uint32_t gid) {
      if (gid == none || gid >= max_groups) {
        fprintf(stderr, "alaska kbe: group %u is outside 1..%lu\n", gid, max_groups - 1);
        abort();
      }
    }

    uint32_t *m_gid, *m_next, *m_prev;  // per HID
    uint32_t *m_head, *m_count;         // per group
  };

}  // namespace alaska::kbe
