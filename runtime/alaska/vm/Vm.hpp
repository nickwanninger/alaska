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

// Svalbard VM: virtual memory for objects, in user space, on handle faults.
//
// The runtime keeps the bytes of resident objects under a budget. When it must make space, it
// moves cold objects to a store in groups (cohorts) and marks their handles invalid. The next
// access to one of them is a handle fault, and the handler brings back the whole cohort.
//
// Each live handle is in one of three states. The state is in the handle table entry (HTE):
//
//   hot   address                          no fault
//   cold  INVALID | address                minor fault: the handler clears INVALID
//   out   INVALID | OUT | guard(record)    major fault: the handler swaps the cohort in
//
// The Yukon HTLB reads HTE bits 63:61 and the kernel ignores bits 63:59, so OUT and PREFETCHED
// are software bits.
//
// With clean=on, a swap-in keeps the record, and the objects that it brings back are clean:
// NO_WRITE (bit 61) is set, so the first write faults and the handler clears it. An eviction of
// an object that is still clean needs no copy: the HTE points to the old record again. The
// kernel writes user memory through its own translation, so it must clear NO_WRITE itself (Linux
// svalbard/feat-handle-uaccess); without that, clean=on can lose a write by a system call. A cold
// object keeps its address, so the kernel can still read it in a system call. An out object has an
// address in a PROT_NONE guard range, so a system call gets EFAULT and never reads stale bytes.
//
// Access tracking is CLOCK. A hand moves over the handle IDs. A hot handle that the hand
// passes becomes cold. If the program uses it before the hand comes back, a minor fault makes
// it hot again. A cold handle that the hand reaches is a victim. The hand moves only when the
// runtime must evict.
//
// Placement decides which objects share a cohort. With place=cohort, a swap-in puts objects on
// cohort pages (CohortPage.hpp) in the order in which the program uses them, and a victim on such
// a page leaves with its cold neighbors. An object on a size-class page (new, or place=sized)
// gets its cohort from the policy cohort=.
//
// The VM never accesses memory through a handle, so a handle fault cannot occur in it.
//
// Configuration: ALASKA_VM (or YUKON_VM in libyukon), for example
//   budget_kb=16384,cohort=reach:16,store=lz4
// See Config in Vm.cpp for every key.

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace alaska::vm {

  // HTE bits.
  inline constexpr uint64_t hteInvalid = 1UL << 63;     // HTLB: each access faults
  inline constexpr uint64_t hteNoWrite = 1UL << 61;     // HTLB: each write faults (clean=on)
  inline constexpr uint64_t hteOut = 1UL << 60;         // the bytes are in the store
  inline constexpr uint64_t htePrefetched = 1UL << 59;  // cold because a swap-in brought it
  inline constexpr uint64_t hteStateBits = hteInvalid | hteOut | htePrefetched;

  enum class State { Hot, Cold, Out };

  // The state of a live HTE value.
  inline State stateOf(uint64_t hte) {
    if ((hte & hteInvalid) == 0) return State::Hot;
    return (hte & hteOut) ? State::Out : State::Cold;
  }


  // True if a budget is set. Without one, every hook is a no-op.
  extern bool active;

  // Read the configuration from the environment variable `variable`. The library
  // constructor calls it.
  void init(const char *variable);

  // Apply a configuration string, as in the environment variable. Returns false if it is not
  // valid. Keys that the string does not name keep their defaults. For tests and init.
  bool configure(const char *spec);


  //=========================
  // Allocator hooks (VmHandleMode)
  //=========================

  // Make space for a new object of `bytes` (its slot size) before the allocator takes a slot,
  // and count it as resident.
  void reserve(size_t bytes);

  // Free the object of a live base handle. Returns true if the VM freed it (the object was out
  // or on a cohort page); otherwise the allocator must free it, and this call already removed its
  // bytes from the resident count.
  bool release(void *handle);

  // The object address of a live handle. An out object is swapped in first.
  void *resident(void *handle);

  // The slot size of the object of a live handle, in any state. It does not swap the object in.
  size_t usableSize(void *handle);


  //=========================
  // Faults
  //=========================

  // Handle a fault on handle ID `hid`. Returns true if the access can run again, false if the
  // fault is not a VM fault.
  bool handleFault(uint64_t hid);

  // True with fault_sites=on. Then the entry calls faultAt() before handleFault(), with the program
  // counter of the access and the return address register at that point.
  extern bool countsFaultSites;
  void faultAt(uint64_t pc, uint64_t ra);


  //=========================
  // Counters
  //=========================

  // Print the counters as `<prefix>_<NAME>=<value>` lines. With `sinceMark`, the counters are
  // the changes since the last mark().
  void printStats(const char *prefix, bool sinceMark);

  // Remember the counters, for printStats(prefix, true).
  void mark();

  // The main counters, for tests.
  struct Snapshot {
    uint64_t minorFaults;
    uint64_t prefetchUsed;
    uint32_t groupLimit;    // the most objects of a group; adapt=on changes it
    uint64_t majorFaults;
    uint64_t objectsOut;
    uint64_t recordsOut;
    uint64_t objectsIn;
    uint64_t prefetched;
    uint64_t outFrees;
    uint64_t promotions;
    uint64_t cleanOut;
    uint64_t writeFaults;
    int64_t residentBytes;
    uint64_t storeBytes;    // the live records
    uint64_t storeMemory;   // the pages of the log
    uint64_t recordsMoved;  // by the compaction of the log
  };
  Snapshot snapshot();

}  // namespace alaska::vm
