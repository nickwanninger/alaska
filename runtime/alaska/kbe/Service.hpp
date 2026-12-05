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

// Software emulation of handle faults (kernel bypass exceptions on Yukon).
//
// The service is a fake virtual memory system over handles. A strategy
// (Strategy.hpp) decides which handles are in one cohort. A cohort is resident
// or not. Each handle of a cohort that is not resident has the invalid bit (63)
// in its HTE, so a translation of it faults. A fault makes the cohort of the
// handle resident, and every handle in the cohort becomes valid again. The
// budget is in object bytes: while the resident cohorts hold more bytes than
// the budget, the oldest resident cohort is evicted (FIFO), and its handles
// become invalid. The budget is the same for each strategy, so their fault
// counts compare.
//
// A new allocation makes its cohort resident, as a first touch of a page does.
// That is not a fault. Objects do not move, so the emulation only changes when
// faults happen.
//
// With measure=1, the service also measures the use of each cohort it brings
// back. The other members of the cohort (not the handle that faulted or was
// allocated) are prefetched: they get the traced bit (60) instead of a clean
// HTE. Software translation faults on bit 60 too, so the first use of a
// prefetched handle comes to the service. It counts the handle as used, clears
// the bit, and the access goes on; this is not a fault. A prefetched handle
// that is evicted or freed before any use is unused. Runs are slower, but the
// fault counts do not change. The Yukon HTLB does not read bit 60, so this
// works only in the emulation.
//
// With trace=K, the service emulates the sampling trace of the hardware. A
// handle is sampled (1 in K, by a hash of its HID) at allocation, and it keeps
// the traced bit while it is valid, so each of its translations comes to the
// service. A model of the HTLB cache (HtlbCache<8, 4>, as htlb_simple.scala)
// decides which of them are refills: only a miss pushes the HID into the
// trace queue, a ring of trace_queue entries that drops its oldest entry when
// it is full. A fault on a sampled handle is a refill too. After each `poll`
// pushes, the service pops the queue and gives the HIDs, oldest first, to the
// strategy (on_trace). The model sees only the translations of sampled
// handles, so with K > 1 it gets more hits than the hardware.
//
// The runtime makes a service if Configuration::kbe or ALASKA_KBE is set (see
// Config::parse). At exit, rt/init.cpp writes the statistics to the file in
// ALASKA_KBE_STATS, or to stderr.
namespace alaska::kbe {

  constexpr uint64_t max_trace_queue = 4096;

  struct Config {
    // The strategy spec "name:N", for example "hid:64" (Strategy.hpp).
    char strategy[32] = "hid:64";
    // Resident object bytes, in KiB. 0: no limit, so no cohort is ever evicted.
    uint64_t budget_kb = 0;
    // Measure the use of prefetched handles (see above).
    bool measure = false;
    // The sampling trace (see above). 0: off; K: trace 1 in K handles.
    uint64_t trace = 0;
    // Entries in the trace queue.
    uint64_t trace_queue = 32;
    // Pushes to the trace queue between polls.
    uint64_t poll = 32;

    // Parse "strategy=NAME:N,budget_kb=N,measure=0|1,trace=K,trace_queue=Q,poll=P".
    // Returns false on an error, with a message in `err`.
    bool parse(const char *spec, char *err, size_t errlen);
  };

  // Facts about the runtime that a strategy can use.
  struct HeapInfo {
    uintptr_t heap_base = 0;  // start of the object heap
  };

  struct Stats {
    uint64_t faults = 0;               // calls to on_fault
    uint64_t fault_handles = 0;        // handles made valid by faults
    uint64_t fault_bytes = 0;          // object bytes of the cohorts that faults made resident
    uint64_t spurious_faults = 0;      // faults on a cohort that was already resident
    uint64_t moves = 0;                // handles that the strategy moved to another cohort
    uint64_t alloc_fills = 0;          // cohorts made resident by an allocation
    uint64_t alloc_fill_handles = 0;   // handles made valid by alloc fills
    uint64_t evictions = 0;            // cohorts evicted
    uint64_t evicted_handles = 0;      // handles made invalid by evictions
    uint64_t evicted_bytes = 0;        // object bytes of the evicted cohorts
    uint64_t resident_peak = 0;        // most resident cohorts at one time
    uint64_t resident_bytes_peak = 0;  // most resident object bytes at one time
    // measure=1 only. At exit, prefetched = used + unused + still on probation.
    uint64_t prefetch_handles = 0;  // members brought back with a cohort, not the trigger
    uint64_t prefetch_bytes = 0;
    uint64_t used_handles = 0;  // prefetched, then used before eviction or free
    uint64_t used_bytes = 0;
    uint64_t unused_handles = 0;  // prefetched, then evicted or freed with no use
    uint64_t unused_bytes = 0;
    // trace=K only.
    uint64_t trace_hits = 0;    // translations of sampled handles that hit the HTLB model
    uint64_t trace_pushes = 0;  // refills of sampled handles: pushes to the trace queue
    uint64_t trace_drops = 0;   // entries dropped from a full queue before a poll
    uint64_t trace_polls = 0;
    uint64_t trace_popped = 0;  // entries given to the strategy
  };

  // The interface of the runtime to the service. ServiceImpl<Strategy> in
  // Service.cpp implements it, so the strategy calls are not virtual.
  class Service : public alaska::InternalHeapAllocated {
   public:
    virtual ~Service() = default;

    // `m` holds a new object: put it in a cohort, and make the cohort resident.
    virtual void on_alloc(alaska::Mapping *m) = 0;
    // `m` is about to be freed: it leaves its cohort.
    virtual void on_free(alaska::Mapping *m) = 0;
    // A translation of `m` faulted: make its cohort resident. `m` is valid at return.
    virtual void on_fault(alaska::Mapping *m) = 0;

    virtual Stats stats(void) = 0;
    virtual uint64_t resident_cohorts(void) = 0;
    virtual uint64_t resident_bytes(void) = 0;
    virtual uint32_t cohort_of(alaska::Mapping *m) = 0;
    virtual bool is_resident(alaska::Mapping *m) = 0;
    virtual const char *strategy_name(void) const = 0;

    const Config &config(void) const { return m_config; }
    // One line: "ALASKA_KBE strategy=.. budget_kb=.. faults=.. ...".
    void print_stats(FILE *out);

   protected:
    explicit Service(const Config &config)
        : m_config(config) {}
    Config m_config;
  };

  // Make a service from a spec string (see Config::parse). Returns nullptr on
  // an error, with a message in `err`.
  Service *try_create(const char *spec, const HeapInfo &heap, char *err, size_t errlen);
  // The same, but aborts on an error.
  Service *create(const char *spec, const HeapInfo &heap);
}  // namespace alaska::kbe
