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
#include <alaska/alaska.hpp>
#include <ck/lock.h>
#include <ck/ring.h>

namespace alaska {
  class HandleTable;
}

// Software emulation of handle faults (kernel bypass exceptions on Yukon).
//
// The service is a fake virtual memory system over handles. It puts handles
// into groups. A group is resident or not. Each handle of a group that is not
// resident has the invalid bit (63) in its HTE, so a translation of it faults.
// A fault makes the group of the handle resident, and every handle in the
// group becomes valid again. When more groups are resident than the budget
// allows, the oldest resident group is evicted (FIFO).
//
// A new allocation makes its group resident, as a first touch of a page does.
// That is not a fault. Objects do not move, so the emulation only changes when
// faults happen.
//
// The runtime makes a service if Configuration::kbe or ALASKA_KBE is set (see
// Config::parse). At exit, rt/init.cpp writes the statistics to the file in
// ALASKA_KBE_STATS, or to stderr.
namespace alaska::kbe {

  struct Config {
    // HIDs per group: a power of two, at most one handle slab.
    uint64_t group_hids = 64;
    // Resident groups. 0: no limit, so no group is ever evicted.
    uint64_t budget = 0;

    // Parse "group=N,budget=N". Returns false on an error, with a message in `err`.
    bool parse(const char *spec, char *err, size_t errlen);
  };

  struct Stats {
    uint64_t faults = 0;              // calls to on_fault
    uint64_t fault_handles = 0;       // handles made valid by faults
    uint64_t fault_bytes = 0;         // object bytes made valid by faults
    uint64_t spurious_faults = 0;     // faults on a group that was already resident
    uint64_t alloc_fills = 0;         // groups made resident by an allocation
    uint64_t alloc_fill_handles = 0;  // handles made valid by alloc fills
    uint64_t evictions = 0;           // groups evicted
    uint64_t evicted_handles = 0;     // handles made invalid by evictions
    uint64_t resident_peak = 0;       // most resident groups at one time (also with no budget)
  };

  class Service final : public alaska::InternalHeapAllocated {
   public:
    explicit Service(const Config &config);
    ~Service();

    // `m` holds a new object: make its group resident.
    void on_alloc(alaska::Mapping *m);
    // A translation of `m` faulted: make its group resident. `m` is valid at return.
    void on_fault(alaska::Mapping *m);

    Stats stats(void);
    uint64_t resident_groups(void);
    bool is_resident(alaska::Mapping *m);
    const Config &config(void) const { return m_config; }

    // One line: "ALASKA_KBE group=.. budget=.. faults=.. ...".
    void print_stats(FILE *out);

   private:
    uint64_t group_of(alaska::Mapping *m) const;
    // Set or clear the invalid bit of each handle in the group. Returns the
    // number of handles that changed, and adds their object bytes to `bytes`.
    uint64_t set_group_invalid(uint64_t gid, bool invalid, uint64_t *bytes);
    // Make `gid` resident and evict groups over the budget. The lock is held.
    // Returns false if the group was already resident.
    bool make_resident(uint64_t gid, uint64_t *handles, uint64_t *bytes);

    Config m_config;
    ck::mutex m_lock;
    Stats m_stats;

    uint64_t m_ngroups = 0;
    uint8_t *m_resident = nullptr;  // one flag per group (mmap, lazily backed)
    uint64_t m_nresident = 0;       // resident groups
    // The resident groups, oldest first. Empty if there is no budget.
    ck::ring<uint64_t> m_fifo;
  };

  // Make a service from a spec string (see Config::parse). Aborts on a bad spec.
  Service *create(const char *spec);
}  // namespace alaska::kbe
