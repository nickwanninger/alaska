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

// The Svalbard VM. Vm.hpp describes the handle states and the CLOCK hand. This file has four
// parts, in the order that an eviction uses them:
//
//   1. Handle table access: HTE addresses, liveness, the hand.
//   2. Cohorts: which objects leave together with a victim.
//   3. The store: records of cohort bytes, copied or compressed.
//   4. Swap out, swap in, and the entry points (allocator hooks and faults).
//
// One lock serializes all work that changes the store or moves bytes. A minor fault does not
// take the lock: it clears the invalid bit with a CAS, and a swap-out that races with it sees
// its CAS fail and keeps the object resident.

#include <alaska/vm/CohortPage.hpp>
#include <alaska/vm/StoreDictionary.hpp>
#include <alaska/vm/StoreLog.hpp>
#include <alaska/vm/Vm.hpp>
#include <alaska/vm/WordCodec.hpp>

#include <alaska/alloc/Region.hpp>
// The fast-reset compression entry is in the static part of the LZ4 API.
#define LZ4_STATIC_LINKING_ONLY
#include <alaska/compression/lz4.h>
#include <alaska/util/Logger.hpp>
#include <rt/Allocator.hpp>

#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

extern "C" void *__libc_malloc(size_t size);
extern "C" void __libc_free(void *pointer);

namespace alaska::vm {

  using alloc::MappingSlot;
  using Objects = alaska::RuntimeObjects;

  bool active = false;



  //=========================
  // Configuration and counters
  //=========================

  enum class CohortKind { Object, Page, Reach, Near };
  enum class StoreKind { Copy, Lz4, Mixed, Dict };

  static constexpr uint32_t maxDeferred = 4096;

  // The keys of ALASKA_VM / YUKON_VM.
  struct Config {
    // budget_kb: the limit on the bytes of resident objects (slot sizes). 0 turns the VM off.
    uint64_t budgetBytes = 0;
    // low_pct: an eviction stops when the resident bytes are at this percent of the budget.
    uint64_t lowPercent = 95;
    // cohort=object | page | reach:N | near:N
    CohortKind cohort = CohortKind::Reach;
    uint32_t cohortMax = 16;
    // defer=N: a victim whose cohort is the victim alone waits until N later ones wait too. An
    // object that holds no handles has no cohort of its own, but it can join the cohort of an
    // object that points to it, if the hand reaches that object in the meantime. At most 4096.
    uint32_t defer = 0;
    // place=sized | cohort: where a swap-in puts objects. sized: in the size-class pages of the
    // allocator. cohort: in cohort pages, which also give the cohort of their objects.
    bool placeCohort = false;
    // staging=on | off: with place=cohort, where the prefetched members of a swap-in go. on: to a
    // staging page, and each moves to the Used page at its first use. off: to the Used page with
    // the faulting object, in the order of the record. With prefetch=hot, a swap-in then costs no
    // later faults, but members that the program does not use stay in the group.
    bool staging = true;
    // pause: with place=cohort, which faults share a group. 0: each major fault starts a group, so
    // the objects that came back together leave together. N: a fault joins the group of the last
    // one if the program ran at most N cycles in between. Then the VM can learn groups that the
    // pointers do not show, but it reads the cycle counter twice in each major fault.
    uint64_t pause = 0;
    // rejoin=on | off: with place=cohort and cohort=reach:N, a group that leaves a cohort page with
    // fewer than N / 2 members also takes the cold objects that a pointer walk from its members
    // finds. Without it, groups can only get smaller: objects that came back in separate faults leave
    // separately, and a structure falls apart after some evictions.
    bool rejoin = false;
    // adapt=on | off: with cohort=reach:N or near:N, choose the group limit between 4 and N from the
    // share of the members that the program uses after a swap-in. See adaptGroupLimit().
    bool adapt = false;
    // store=copy | lz4 | mixed | dict. mixed: the word codec (WordCodec.hpp) for records below 256
    // bytes, and LZ4 for the others. dict: LZ4 with a shared dictionary (StoreDictionary.hpp), and
    // mixed until the dictionary is ready. A record that a codec does not make smaller is stored as a copy.
    StoreKind store = StoreKind::Lz4;
    // dict_sample_kb: with store=dict, the bytes of records that the dictionary is chosen from. One
    // of 16 records goes to the sample.
    size_t dictSampleBytes = 256 * 1024;
    // lz4_accel: the acceleration of LZ4, 1 or more. LZ4 looks for a repetition at each byte, and
    // takes larger steps through data that does not compress if this is higher. On the records of
    // Redis and Lua, 4 takes 20 to 40 % less work and gives 3 to 10 % larger records.
    int lz4Acceleration = 1;
    // prefetch=cold | hot: the state of the objects that a swap-in brings with the faulting
    // one. Cold costs a minor fault on first use and shows which prefetches the program uses.
    bool prefetchCold = true;
    // compact=on | off: move the objects of sparse pages to other pages and release the empty
    // pages, so that the object pages follow the budget.
    bool compact = true;
    // compact_pct: a page with live slots below this percent of its bytes is sparse.
    uint64_t compactPercent = 50;
    // slack_pct: compaction runs when the object pages exceed the budget by this percent.
    uint64_t slackPercent = 25;
    // cohort_pct: the same limit for cohort pages. They do not reuse holes, so they need a
    // higher one. A page at p percent costs p / (100 - p) bytes of copies for each byte that it
    // gives back.
    uint64_t cohortPercent = 75;
    // cohort_evict=on | off: a trim evicts the cold objects of a sparse cohort page, with their
    // cohorts, and copies only the hot ones. Off: it copies all of them.
    bool cohortEvict = true;
    // compact_every_pct: a compaction of the size-class pages runs at most once per this percent
    // of the budget in evicted bytes. It scans every page of the cache, so it must be rare. The
    // interval doubles, up to four times this value, while a compaction releases less than 2 %
    // of the pages, and starts again at this value when one releases more.
    uint64_t compactEveryPercent = 12;
    // compact_growth_pct: a compaction also runs, whatever the interval, when the pages grew by
    // this percent of the budget since the last one. With place=cohort, the objects that come back
    // leave holes in the size-class pages, and the pages can grow long before the interval ends.
    // 0: only the interval counts.
    uint64_t compactGrowthPercent = 5;
    // clean=on | off: keep the record after a swap-in and track writes with NO_WRITE (Vm.hpp).
    bool clean = false;
    // arena=on | off: records up to 4 KB go to a compacted log (StoreLog.hpp), or all records come
    // from glibc.
    bool arena = true;
    // store_slack_pct: the holes of the log can take this percent of its live bytes.
    uint32_t storeSlackPercent = 5;
    // dump=PATH: append the uncompressed bytes of each record to a file, for offline studies of
    // the store. For each record: the number of members and the raw bytes (32 bits each), then the
    // HID (32 bits) and the size class (32 bits) of each member, then the object bytes.
    int dump = -1;
    // fault_delay: cycles that each major fault waits before its swap-in, as a model of a store
    // in far memory (the transfer time of a remote fetch). 0: the store is local.
    uint64_t faultDelay = 0;
    // timers=on | off: count the cycles of each step (the *_CYCLES counters). A read of the cycle
    // counter waits for an empty pipeline and store queue on BOOM, as a fence does, and a major
    // fault with its swap-out reads it about 18 times. Off: the counters stay 0.
    bool timers = false;
    // fault_sites=on | off: count the major faults of each instruction and return address, and
    // print the most frequent ones (FAULT_SITE) with the counters.
    bool faultSites = false;
  };

  // Event counters. Only the thread that holds the lock writes them, except the counters of minor
  // faults and first writes (see count()).
  struct Stats {
    uint64_t minorFaults;
    uint64_t prefetchUsed;  // minor faults on objects that a swap-in prefetched
    uint64_t limitChanges;  // changes of the group limit (adapt=on)
    uint64_t majorFaults;
    uint64_t handSteps;
    uint64_t coldMarks;  // hot handles that the hand made cold
    uint64_t evictFailures;
    uint64_t deferred;     // victims without a cohort that had to wait (defer=N)
    uint64_t objectsWalked;  // objects whose contents a pointer walk read (cohort=reach:N)
    uint64_t deferredOut;  // of those, the ones that left alone after the wait
    uint64_t recordsOut;
    uint64_t objectsOut;
    uint64_t bytesOut;
    uint64_t storedBytesOut;
    uint64_t staleMembers;  // members that the program touched during their swap-out
    uint64_t objectsIn;
    uint64_t bytesIn;
    uint64_t prefetched;  // objects that a swap-in brought besides the faulting one
    uint64_t outFrees;    // frees of out objects, without a swap-in
    uint64_t explicitSwapIns;
    uint64_t compactions;
    uint64_t pagesReleased;
    uint64_t objectsMoved;
    uint64_t bytesMoved;
    uint64_t promotions;  // first uses that moved an object off a staging page
    uint64_t groups;      // groups that a major fault or a pause started
    // Cycles (rdcycle on RISC-V, the TSC on x86) in each part of the VM. 0 with timers=off.
    uint64_t cleanOut;     // objects that left without a copy (clean=on)
    uint64_t writeFaults;  // first writes to clean objects (clean=on)
    uint64_t evictCycles;
    uint64_t swapInCycles;
    uint64_t compactCycles;
    uint64_t gatherCycles;  // part of evictCycles: cohort formation (the pointer walk)
    uint64_t writeCycles;   // part of evictCycles: copy and compression into the record
    uint64_t readCycles;    // part of swapInCycles: decompression
    // The steps of a swap-out, in evictions and in trims: the cold marks before the copy, the
    // change of the HTEs after it, and the free of the slots.
    uint64_t coldCycles;
    uint64_t outCycles;
    uint64_t freeCycles;
    uint64_t trimCycles;      // part of compactCycles: trims of cohort pages, with their swap-outs
    uint64_t trimObjectsOut;  // objects that left in a trim
    uint64_t minorCycles;     // minor faults, from the entry of handleFault to its end
    uint64_t promoteCycles;   // part of minorCycles: moves off a staging page
    uint64_t recordsMoved;    // records that the compaction of the store copied
    uint64_t lockedSizes;     // usableSize calls that took the lock
  };

  static inline uint64_t now() {
#if defined(__riscv)
    uint64_t cycles;
    asm volatile("rdcycle %0" : "=r"(cycles));
    return cycles;
#elif defined(__x86_64__)
    return __builtin_ia32_rdtsc();
#else
    return 0;
#endif
  }


  static Config config;


  // The cycle counter for the step counters: 0 with timers=off.
  static inline uint64_t timer() { return config.timers ? now() : 0; }


  static Stats stats;
  static Stats marked;

  // Gauges.
  //
  // The resident bytes are the sum of a shared count and one part in each thread. malloc and free
  // change only the part of their thread: BOOM empties its pipeline for an atomic instruction. A
  // thread adds its part to the shared count when it reaches 4 KB, so the shared count is wrong by
  // less than 4 KB for each thread. The part of a thread that exits is lost.
  static int64_t sharedResident = 0;  // atomic
  static __thread __attribute__((tls_model("initial-exec"))) int64_t threadResident = 0;
  static constexpr int64_t publishBytes = 4096;
  static uint64_t storeBytes = 0;
  static uint64_t storePeak = 0;
  static uint64_t recordsLive = 0;

  // Change the resident bytes, and return them as this thread sees them.
  static inline int64_t addResident(int64_t bytes) {
    int64_t part = threadResident + bytes;
    if (part >= publishBytes || part <= -publishBytes) [[unlikely]] {
      threadResident = 0;
      return __atomic_add_fetch(&sharedResident, part, __ATOMIC_RELAXED);
    }
    threadResident = part;
    return __atomic_load_n(&sharedResident, __ATOMIC_RELAXED) + part;
  }


  static inline int64_t residentBytes() {
    return __atomic_load_n(&sharedResident, __ATOMIC_RELAXED) + threadResident;
  }


  // Add to a counter that several threads write without the lock. Two threads at the same time
  // can lose a count, which is cheaper than an atomic instruction in each minor fault.
  static inline void count(uint64_t &counter, uint64_t amount) {
    __atomic_store_n(&counter, __atomic_load_n(&counter, __ATOMIC_RELAXED) + amount,
                     __ATOMIC_RELAXED);
  }


  // Bytes evicted since the last compaction (see compact_every_pct).
  static uint64_t evictedSinceCompaction = 0;
  // The factor on compact_every_pct: 1, 2 or 4.
  static uint64_t compactBackoff = 1;
  // The page bytes after the last compaction (see compact_growth_pct).
  static uint64_t compactedBytes = 0;


  static bool parseConfig(const char *spec) {
    char buffer[256];
    strncpy(buffer, spec, sizeof(buffer) - 1);
    buffer[sizeof(buffer) - 1] = '\0';

    char *save = nullptr;
    for (char *item = strtok_r(buffer, ",", &save); item; item = strtok_r(nullptr, ",", &save)) {
      char *value = strchr(item, '=');
      if (value == nullptr) {
        alaska::printf("VM: '%s' has no value\n", item);
        return false;
      }
      *value++ = '\0';

      if (strcmp(item, "budget_kb") == 0) {
        config.budgetBytes = strtoull(value, nullptr, 0) * 1024;
      } else if (strcmp(item, "low_pct") == 0) {
        config.lowPercent = strtoull(value, nullptr, 0);
      } else if (strcmp(item, "cohort") == 0) {
        if (strcmp(value, "object") == 0) {
          config.cohort = CohortKind::Object;
        } else if (strcmp(value, "page") == 0) {
          config.cohort = CohortKind::Page;
        } else if (strncmp(value, "reach:", 6) == 0) {
          config.cohort = CohortKind::Reach;
          config.cohortMax = strtoul(value + 6, nullptr, 0);
        } else if (strncmp(value, "near:", 5) == 0) {
          config.cohort = CohortKind::Near;
          config.cohortMax = strtoul(value + 5, nullptr, 0);
        } else {
          alaska::printf("VM: unknown cohort '%s'\n", value);
          return false;
        }
      } else if (strcmp(item, "defer") == 0) {
        config.defer = strtoul(value, nullptr, 0);
        if (config.defer > maxDeferred) {
          alaska::printf("VM: defer is at most %u\n", maxDeferred);
          return false;
        }
      } else if (strcmp(item, "place") == 0) {
        config.placeCohort = strcmp(value, "cohort") == 0;
      } else if (strcmp(item, "staging") == 0) {
        config.staging = strcmp(value, "on") == 0;
      } else if (strcmp(item, "adapt") == 0) {
        config.adapt = strcmp(value, "on") == 0;
      } else if (strcmp(item, "rejoin") == 0) {
        config.rejoin = strcmp(value, "on") == 0;
      } else if (strcmp(item, "pause") == 0) {
        config.pause = strtoull(value, nullptr, 0);
      } else if (strcmp(item, "store") == 0) {
        if (strcmp(value, "copy") == 0) {
          config.store = StoreKind::Copy;
        } else if (strcmp(value, "lz4") == 0) {
          config.store = StoreKind::Lz4;
        } else if (strcmp(value, "mixed") == 0) {
          config.store = StoreKind::Mixed;
        } else if (strcmp(value, "dict") == 0) {
          config.store = StoreKind::Dict;
        } else {
          alaska::printf("VM: unknown store '%s'\n", value);
          return false;
        }
      } else if (strcmp(item, "lz4_accel") == 0) {
        config.lz4Acceleration = atoi(value);
      } else if (strcmp(item, "dict_sample_kb") == 0) {
        config.dictSampleBytes = strtoull(value, nullptr, 0) * 1024;
      } else if (strcmp(item, "prefetch") == 0) {
        config.prefetchCold = strcmp(value, "cold") == 0;
      } else if (strcmp(item, "compact") == 0) {
        config.compact = strcmp(value, "on") == 0;
      } else if (strcmp(item, "compact_pct") == 0) {
        config.compactPercent = strtoull(value, nullptr, 0);
      } else if (strcmp(item, "cohort_evict") == 0) {
        config.cohortEvict = strcmp(value, "on") == 0;
      } else if (strcmp(item, "cohort_pct") == 0) {
        config.cohortPercent = strtoull(value, nullptr, 0);
      } else if (strcmp(item, "compact_every_pct") == 0) {
        config.compactEveryPercent = strtoull(value, nullptr, 0);
      } else if (strcmp(item, "compact_growth_pct") == 0) {
        config.compactGrowthPercent = strtoull(value, nullptr, 0);
      } else if (strcmp(item, "slack_pct") == 0) {
        config.slackPercent = strtoull(value, nullptr, 0);
      } else if (strcmp(item, "store_slack_pct") == 0) {
        config.storeSlackPercent = strtoul(value, nullptr, 0);
      } else if (strcmp(item, "arena") == 0) {
        config.arena = strcmp(value, "on") == 0;
      } else if (strcmp(item, "dump") == 0) {
        config.dump = open(value, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (config.dump < 0) {
          alaska::printf("VM: cannot open the dump file '%s'\n", value);
          return false;
        }
      } else if (strcmp(item, "fault_delay") == 0) {
        config.faultDelay = strtoull(value, nullptr, 0);
      } else if (strcmp(item, "clean") == 0) {
        config.clean = strcmp(value, "on") == 0;
      } else if (strcmp(item, "fault_sites") == 0) {
        config.faultSites = strcmp(value, "on") == 0;
      } else if (strcmp(item, "timers") == 0) {
        config.timers = strcmp(value, "on") == 0;
      } else {
        alaska::printf("VM: unknown key '%s'\n", item);
        return false;
      }
    }
    return true;
  }



  //=========================
  // The lock
  //=========================

  // A spin lock that yields. The holder never faults (the VM does not access memory through
  // handles), so a fault in the holder is a bug: handleFault refuses it instead of deadlocking.
  static int lockWord = 0;
  static __thread bool holding = false;

  static void lock() {
    while (__atomic_exchange_n(&lockWord, 1, __ATOMIC_ACQUIRE) != 0) {
      sched_yield();
    }
    holding = true;
  }


  static void unlock() {
    holding = false;
    __atomic_store_n(&lockWord, 0, __ATOMIC_RELEASE);
  }


  [[noreturn]] static void fatal(const char *message) {
    alaska::printf("VM: %s\n", message);
    abort();
  }



  //=========================
  // Handle table access
  //=========================

  // The first entry of a slab that is a handle (the slab descriptor occupies the entries before
  // it).
  static constexpr uint64_t firstEntry =
      (sizeof(alloc::Slab) + sizeof(MappingSlot) - 1) / sizeof(MappingSlot);
  static constexpr uint64_t entriesPerSlab = alloc::slabBytes / sizeof(MappingSlot);


  static uint64_t *hteOf(uint64_t hid) {
    return reinterpret_cast<uint64_t *>(alloc::slabBase + (hid << ALASKA_SQUEEZE_BITS));
  }


  static uint64_t hidOf(const void *hte) {
    return (reinterpret_cast<uintptr_t>(hte) - alloc::slabBase) >> ALASKA_SQUEEZE_BITS;
  }


  // Read an HTE without a fence. The readers use the value as an address (the object, its header,
  // its page), and both RISC-V and x86 order a load after the load that gave its address. All
  // other state of the VM is under the lock. An acquire load is a load and a fence on RISC-V, and
  // a fence empties the pipeline of BOOM; malloc, free and malloc_usable_size come through here.
  static uint64_t load(uint64_t *hte) { return __atomic_load_n(hte, __ATOMIC_RELAXED); }


  // The address of `hte`, computed from `value`, so that a load from it comes after the load that
  // gave `value`.
  static uint64_t *after(uint64_t value, uint64_t *hte) {
#if defined(__riscv)
    uint64_t zero;
    __asm__ volatile("xor %0, %1, %1" : "=r"(zero) : "r"(value));
    return hte + zero;
#else
    // x86 keeps the order of loads; this stops the compiler.
    __atomic_signal_fence(__ATOMIC_ACQUIRE);
    (void)value;
    return hte;
#endif
  }


  static bool swap(uint64_t *hte, uint64_t expected, uint64_t desired) {
    return __atomic_compare_exchange_n(hte, &expected, desired, false, __ATOMIC_ACQ_REL,
                                       __ATOMIC_RELAXED);
  }


  // Drop the HID from the HTLB after a change of its HTE.
  static void invalidate(uint64_t *hte) { reinterpret_cast<alaska::Mapping *>(hte)->invalidate(); }


  // Drop the HID from the HTLB without the fence that orders younger accesses after it. The
  // caller calls fence() before anything that depends on the new entry: freeing the old slot,
  // or copying bytes that the program may still write. A cold mark needs no fence, because a
  // stale hot entry only delays the next sample.
  static void invalidateLater(uint64_t *hte) {
#if defined(__riscv) && !defined(ALASKA_YUKON_NO_HARDWARE) && \
    (ALASKA_YUKON_INVAL == 1 || ALASKA_YUKON_INVAL == 2)
    uint64_t command = (3UL << 62) | (uint64_t(hidOf(hte)) << 32) | (1 * 8);
    __asm__ volatile("" ::: "memory");
    *reinterpret_cast<volatile uint64_t *>(command) = 0;
#else
    invalidate(hte);
#endif
  }


  static void fence() {
#if defined(__riscv)
    __asm__ volatile("fence rw, rw" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
  }


  // True if `value`, read from `hte`, is a live mapping. A free entry is zero or links to an
  // entry of its own slab.
  static bool isLive(const uint64_t *hte, uint64_t value) {
    if (value == 0) {
      return false;
    }
    uintptr_t slab = reinterpret_cast<uintptr_t>(hte) & ~(alloc::slabBytes - 1);
    return (value & ~(alloc::slabBytes - 1)) != slab;
  }


  static void *addressOf(uint64_t value) {
    return reinterpret_cast<void *>(value & HTE_MASK_POINTER);
  }


  // The HTE that a word of object memory names, or null if the word is not a live handle.
  static uint64_t *hteOfWord(uint64_t word) {
    if (!alaska::Mapping::is_handle_slow(reinterpret_cast<void *>(word))) {
      return nullptr;
    }
    // The offset bits of the handle land in the low bits of the mapping address.
    uintptr_t address = reinterpret_cast<uintptr_t>(
                            alaska::Mapping::from_handle_safe(reinterpret_cast<void *>(word))) &
                        ~(sizeof(MappingSlot) - 1);
    if (!alloc::isReservedSlab(address) || address % alloc::slabBytes < sizeof(alloc::Slab)) {
      return nullptr;
    }
    auto *hte = reinterpret_cast<uint64_t *>(address);
    return isLive(hte, load(hte)) ? hte : nullptr;
  }


  // The CLOCK hand: the next HTE to visit, and the end of the entries that its slab handed out
  // when the hand came to it. Only the lock holder moves the hand.
  static uint64_t handSlab = 0;
  static uint64_t *handNext = nullptr;
  static uint64_t *handEnd = nullptr;

  // Move the hand to the first entry of the next reserved slab. Returns false if there is none.
  static bool advanceSlab() {
    uint64_t slabs = alloc::slabHighWater();
    for (uint64_t i = 0; i < slabs; i++) {
      handSlab = handSlab + 1 < slabs ? handSlab + 1 : 0;
      uintptr_t base = alloc::slabBase + handSlab * alloc::slabBytes;
      if (!alloc::isReservedSlab(base)) {
        continue;
      }
      // The slab never handed out the entries from its cursor on.
      handNext = reinterpret_cast<uint64_t *>(base) + firstEntry;
      handEnd = reinterpret_cast<uint64_t *>(reinterpret_cast<alloc::Slab *>(base)->cursor);
      if (handNext < handEnd) {
        return true;
      }
    }
    handNext = handEnd = nullptr;
    return false;
  }


  // Advance the hand by one entry. Returns the HTE that it passes, or null if no slab has one.
  static uint64_t *advanceHand() {
    if (handNext == handEnd && !advanceSlab()) {
      return nullptr;
    }
    return handNext++;
  }



  //=========================
  // Cohort pages
  //=========================

  // With place=cohort, a swap-in does not use the size-class pages. The faulting object goes to
  // the end of the open Used page. The other members go to the open Staging page, and move to
  // the Used page when the program uses them. So the order of a Used page is the order in which
  // the program came back to its objects, and objects that it does not use do not join it.
  // Compaction appends to its own two pages, so it does not mix its objects into that order.
  enum Stream { Used, Staging, PackedUsed, PackedStaging, streams };

  static CohortPage *openPages[streams];
  static CohortPage *cohortPages = nullptr;  // the list of all cohort pages
  static uint64_t cohortPageCount = 0;
  // Cohort pages that opened since the last trim (see trimCohortPages).
  static uint64_t openedSinceTrim = 0;

  // One bit per page of the page range: set for cohort pages. It tells the two page kinds apart.
  static constexpr uint64_t pageRangePages = alloc::pageRangeBytes / alloc::pageBytes;
  static uint64_t isCohort[pageRangePages / 64];


  // `data` comes from an HTE that was written after the bit of its page, so this needs no fence
  // (see load).
  static bool onCohortPage(const void *data) {
    uint64_t index = (reinterpret_cast<uintptr_t>(data) - alloc::pageRangeBase) / alloc::pageBytes;
    return (__atomic_load_n(&isCohort[index / 64], __ATOMIC_RELAXED) >> (index % 64)) & 1;
  }


  static void markCohortPage(CohortPage *page, bool set) {
    uint64_t index = (reinterpret_cast<uintptr_t>(page) - alloc::pageRangeBase) / alloc::pageBytes;
    uint64_t mask = 1UL << (index % 64);
    if (set) {
      __atomic_fetch_or(&isCohort[index / 64], mask, __ATOMIC_RELEASE);
    } else {
      __atomic_fetch_and(&isCohort[index / 64], ~mask, __ATOMIC_RELEASE);
    }
  }


  // The size class and the slot size of the resident object at `data`, on either page kind.
  static size_t classAt(const void *data) {
    return onCohortPage(data) ? CohortPage::classOf(data)
                              : Objects::sizeClass(Objects::usableSize(data));
  }


  static size_t sizeAt(const void *data) { return Objects::classSize(classAt(data)); }


  static void releaseCohortPage(CohortPage *page) {
    if (page->previous) {
      page->previous->next = page->next;
    } else {
      cohortPages = page->next;
    }
    if (page->next) {
      page->next->previous = page->previous;
    }
    cohortPageCount--;
    markCohortPage(page, false);
    alloc::releasePage(page);
  }


  // Take a new open page for `stream`. The old one stays in the list, or goes back to the system
  // if all its objects left while it was open.
  static void openCohortPage(Stream stream) {
    CohortPage *old = openPages[stream];
    if (old != nullptr && old->liveBytes == 0) {
      releaseCohortPage(old);
    }

    auto *page = static_cast<CohortPage *>(alloc::reservePage());
    if (page == nullptr) {
      fatal("no memory for a cohort page");
    }
    page->init(stream == Staging || stream == PackedStaging);
    page->next = cohortPages;
    if (cohortPages) {
      cohortPages->previous = page;
    }
    cohortPages = page;
    cohortPageCount++;
    openedSinceTrim++;
    markCohortPage(page, true);
    openPages[stream] = page;
  }


  static void *appendTo(Stream stream, uint64_t *hte, size_t cls, bool newGroup) {
    auto *mapping = reinterpret_cast<MappingSlot *>(hte);
    if (openPages[stream] != nullptr) {
      if (void *data = openPages[stream]->append(mapping, cls, newGroup)) {
        return data;
      }
    }
    openCohortPage(stream);
    return openPages[stream]->append(mapping, cls, true);
  }


  static void removeFromCohortPage(void *data) {
    CohortPage *page = CohortPage::of(data);
    if (!page->remove(data)) {
      return;
    }
    for (CohortPage *open : openPages) {
      if (open == page) {
        return;
      }
    }
    releaseCohortPage(page);
  }


  // The clock of the program: it stands still while the VM works. Only pause=N needs it. The caller
  // of each method holds the lock.
  struct ProgramClock {
    uint64_t entered = 0;  // the cycle counter when the VM started its work
    uint64_t inVm = 0;     // the cycles of all work before that
    uint64_t time = 0;     // the cycles that the program ran until `entered`

    void stop() {
      if (config.pause != 0) {
        entered = now();
        time = entered - inVm;
      }
    }

    void start() {
      if (config.pause != 0) {
        inVm += now() - entered;
      }
    }
  };
  static ProgramClock programClock;


  // The program clock at the last placement on the Used page.
  static uint64_t lastPlacement = 0;


  // Append an object that the program uses now: the object of a major fault, or one that leaves a
  // staging page.
  static void *appendUsed(uint64_t *hte, size_t cls, bool majorFault) {
    bool newGroup = majorFault;
    if (config.pause != 0) {
      newGroup = programClock.time - lastPlacement > config.pause;
    }
    if (newGroup) {
      stats.groups++;
    }
    return appendTo(Used, hte, cls, newGroup);
  }



  //=========================
  // Cohorts
  //=========================

  static constexpr uint32_t maxMembers = 512;
  static constexpr uint64_t maxCohortBytes = 256 * 1024;

  // The most members of a group of objects that came back before: config.cohortMax, or what
  // adapt=on chose. An object that leaves for the first time gives no evidence of its use, and most
  // of these never come back, so their groups have up to config.cohortMax members and compress
  // well. configure() sets it.
  static uint32_t groupLimit = 16;
  // The members of sampled swap-ins that the program used, and those that it did not use before the
  // hand or an eviction reached them, since the last decision.
  static uint64_t sampleUsed = 0;
  static uint64_t sampleUnused = 0;


  // True if the members of this swap-in come back cold, so that their first use is visible. That
  // use costs a minor fault, so only one swap-in of `samplePeriod` is a sample.
  static bool isSample() {
    constexpr uint64_t samplePeriod = 16;
    return config.adapt && stats.majorFaults % samplePeriod == 0;
  }


  // An object that moves costs cycles in and out, and a missing object costs a fault. So a group is
  // worth its members only if the program uses most of them. Decide after each `window` members.
  // The gap between the two limits keeps the group limit stable: smaller groups have a larger
  // used share. A long window keeps a phase that is not typical, such as the load of a database,
  // from deciding alone. The caller holds the lock.
  static void adaptGroupLimit() {
    constexpr uint64_t window = 16384, lowPercent = 65, highPercent = 75;
    constexpr uint32_t smallest = 4;
    uint64_t used = __atomic_load_n(&sampleUsed, __ATOMIC_RELAXED);
    uint64_t total = used + sampleUnused;
    if (total < window) {
      return;
    }

    uint32_t limit = groupLimit;
    if (used * 100 < total * lowPercent && limit / 2 >= smallest) {
      limit /= 2;
    } else if (used * 100 > total * highPercent) {
      limit = limit * 2 < config.cohortMax ? limit * 2 : config.cohortMax;
    }
    stats.limitChanges += limit != groupLimit;
    groupLimit = limit;
    __atomic_store_n(&sampleUsed, 0, __ATOMIC_RELAXED);
    sampleUnused = 0;
  }


  // The objects that leave together. The victim is always the first member.
  struct Cohort {
    uint32_t count;
    uint64_t bytes;
    uint64_t *members[maxMembers];

    bool contains(uint64_t *hte) const {
      for (uint32_t i = 0; i < count; i++) {
        if (members[i] == hte) {
          return true;
        }
      }
      return false;
    }

    // Add a resident object. Returns false if the cohort is full.
    bool add(uint64_t *hte, uint64_t value) {
      size_t size = sizeAt(addressOf(value));
      if (count == maxMembers || bytes + size > maxCohortBytes) {
        return false;
      }
      members[count++] = hte;
      bytes += size;
      return true;
    }
  };


  // cohort=page: every live object that starts in the 4 KB of address space around the victim,
  // hot or cold. This is the unit of kernel paging. It needs the SizedPage layout, which keeps
  // the reverse mapping in a header before each object.
  static void gatherPage(Cohort &cohort, uint64_t *victim) {
#if defined(ALASKA_PAGE_LAYOUT_PACKED)
    (void)cohort;
    (void)victim;
    fatal("cohort=page needs the sized page layout");
#else
    auto data = reinterpret_cast<uintptr_t>(addressOf(load(victim)));
    auto *page = alloc::SizedPage::of(reinterpret_cast<void *>(data));
    uintptr_t stride = alloc::SizedPage::stride(page->sizeClass);
    uintptr_t low = data & ~uintptr_t(4095);
    uintptr_t high = low + 4096;

    for (uintptr_t slot = uintptr_t(page) + alloc::SizedPage::firstSlot; slot < page->cursor;
         slot += stride) {
      uintptr_t object = slot + sizeof(alloc::Slot);
      if (object < low) {
        continue;
      }
      if (object >= high) {
        break;
      }

      // A live slot names its mapping, and the mapping names the slot. A free slot links to
      // another slot of the page, or holds null.
      auto owner = reinterpret_cast<uintptr_t>(reinterpret_cast<alloc::Slot *>(slot)->owner);
      if (!alloc::isReservedSlab(owner) || owner % sizeof(MappingSlot) != 0) {
        continue;
      }
      auto *hte = reinterpret_cast<uint64_t *>(owner);
      uint64_t value = load(hte);
      if (!isLive(hte, value) || reinterpret_cast<uintptr_t>(addressOf(value)) != object) {
        continue;
      }
      if (hte != victim && !cohort.add(hte, value)) {
        return;
      }
    }
#endif
  }


  // cohort=reach:N: a breadth-first walk from the members of the cohort (at first only the victim)
  // through the handles in object contents. Every cold object that it finds joins, up to N members,
  // and the walk goes on from there. It does not pass through hot objects: each object that the
  // walk reads is likely not in the cache, and the cold objects behind a hot one are seldom part of
  // the same structure.
  static void gatherReach(Cohort &cohort) {
    for (uint32_t next = 0; next < cohort.count; next++) {
      stats.objectsWalked++;
      auto *words = static_cast<uint64_t *>(addressOf(load(cohort.members[next])));
      size_t count = sizeAt(words) / sizeof(uint64_t);
      for (size_t i = 0; i < count; i++) {
        uint64_t *hte = hteOfWord(words[i]);
        if (hte == nullptr) {
          continue;
        }
        uint64_t value = load(hte);
        if (stateOf(value) != State::Cold || cohort.contains(hte)) {
          continue;
        }
        if (cohort.count >= config.cohortMax || !cohort.add(hte, value)) {
          return;
        }
      }
    }
  }


  // cohort=near:N: the nearest cold objects by handle ID, at most 2N entries away on each side.
  // The IDs of a slab are handed out in order, so for objects that live long this is close to the
  // order of allocation. The walk reads the handle table only, 8 entries in a cache line.
  static void gatherNear(Cohort &cohort, uint64_t *victim) {
    uintptr_t slab = reinterpret_cast<uintptr_t>(victim) & ~(alloc::slabBytes - 1);
    auto *first = reinterpret_cast<uint64_t *>(slab) + firstEntry;
    auto *end = reinterpret_cast<uint64_t *>(
        alloc::Slab::of(reinterpret_cast<MappingSlot *>(victim))->cursor);

    // Half of the members can come from before the victim, and the rest from after it.
    for (int step = -1; step <= 1; step += 2) {
      uint32_t limit = step < 0 ? 1 + config.cohortMax / 2 : config.cohortMax;
      uint64_t *hte = victim;
      for (uint32_t visited = 0; visited < 2 * config.cohortMax && cohort.count < limit;
           visited++) {
        hte += step;
        if (hte < first || hte >= end) {
          break;
        }
        uint64_t value = load(hte);
        if (isLive(hte, value) && stateOf(value) == State::Cold && !cohort.add(hte, value)) {
          return;
        }
      }
    }
  }


  // The cohort of a victim on a cohort page, for every cohort policy: the nearest cold objects of
  // its group in address order. The walk reads the page and the handle table entries of the
  // neighbors.
  static void gatherGroup(Cohort &cohort, uint64_t *victim) {
    void *start = addressOf(load(victim));
    CohortPage *page = CohortPage::of(start);
    uint8_t group = CohortPage::groupOf(start);

    for (int side = 0; side < 2; side++) {
      bool forward = side == 1;
      uint32_t limit = forward ? groupLimit : 1 + groupLimit / 2;
      void *data = start;
      for (uint32_t visited = 0; visited < 2 * groupLimit && cohort.count < limit;
           visited++) {
        data = forward ? page->after(data) : page->before(data);
        if (data == nullptr || CohortPage::groupOf(data) != group) {
          break;
        }
        uint64_t *hte = CohortPage::entryOf(data);
        uint64_t value = load(hte);
        if (stateOf(value) == State::Cold && !cohort.add(hte, value)) {
          return;
        }
      }
    }
  }


  static void gather(Cohort &cohort, uint64_t *victim) {
    cohort.count = 0;
    cohort.bytes = 0;
    cohort.add(victim, load(victim));

    if (onCohortPage(addressOf(load(victim)))) {
      gatherGroup(cohort, victim);
      if (config.rejoin && config.cohort == CohortKind::Reach &&
          cohort.count < config.cohortMax / 2) {
        gatherReach(cohort);
      }
      return;
    }

    switch (config.cohort) {
      case CohortKind::Object:
        break;
      case CohortKind::Page:
        gatherPage(cohort, victim);
        break;
      case CohortKind::Reach:
        gatherReach(cohort);
        break;
      case CohortKind::Near:
        gatherNear(cohort, victim);
        break;
    }
  }



  //=========================
  // The store
  //=========================

  // The bytes of one cohort. Redis objects average about 50 bytes, so the record is small:
  //
  //   header      4 bytes
  //   gone bits   1 bit for each member: set when the member is no longer in the record (freed
  //               while out, stale, or detached)
  //   classes     1 byte for each member: its size class
  //   HIDs        1 to 5 bytes for each member (MemberIds)
  //   payload     the object bytes in member order, copied or packed
  //
  // The word codec names members by their index, so a member that is gone keeps its HID.

  // Free marks a record that was freed, until the log drops its bytes.
  enum class Encoding { Copy, Lz4, Words, Dictionary, Free };

  // The HIDs of the members, each as its difference from the one before (the first one from 0).
  // Objects that leave together often have near HIDs, so most of them take one byte. The
  // difference d is stored as 2d, or -2d - 1 if it is negative, in 7-bit groups, lowest first;
  // bit 7 of a byte says that another one follows.
  struct MemberIds {
    static constexpr size_t maxBytes = 5;  // for each member

    const uint8_t *in;
    uint32_t hid = 0;


    uint32_t next() {
      uint32_t bits = 0;
      for (uint32_t shift = 0;; shift += 7) {
        uint8_t byte = *in++;
        bits |= uint32_t(byte & 127) << shift;
        if (byte < 128) {
          break;
        }
      }
      hid += (bits >> 1) ^ (0 - (bits & 1));
      return hid;
    }


    // Write `hid` after `previous`. Returns the end of the output.
    static uint8_t *put(uint8_t *out, uint32_t previous, uint32_t hid) {
      int32_t difference = int32_t(hid - previous);
      uint32_t bits = (uint32_t(difference) << 1) ^ uint32_t(difference >> 31);
      while (bits >= 128) {
        *out++ = uint8_t(bits | 128);
        bits >>= 7;
      }
      *out++ = uint8_t(bits);
      return out;
    }
  };


  struct Record {
    uint32_t count : 10;
    uint32_t encodingBits : 3;
    uint32_t bodyBytes : 19;  // the HIDs and the payload

    Encoding encoding() const { return Encoding(encodingBits); }

    bool isGone(uint32_t member) { return goneBits()[member / 8] >> (member % 8) & 1; }
    void setGone(uint32_t member) { goneBits()[member / 8] |= uint8_t(1 << (member % 8)); }
    void clearGone(uint32_t member) { goneBits()[member / 8] &= uint8_t(~(1 << (member % 8))); }

    // True if every member is gone.
    bool isEmpty() {
      for (uint32_t i = 0; i < count; i++) {
        if (!isGone(i)) {
          return false;
        }
      }
      return true;
    }

    static size_t goneBytes(uint32_t count) { return (count + 7) / 8; }
    uint8_t *goneBits() { return reinterpret_cast<uint8_t *>(this + 1); }
    uint8_t *classes() { return goneBits() + goneBytes(count); }
    uint8_t *body() { return classes() + count; }
    MemberIds ids() { return MemberIds{body()}; }

    static size_t bytesFor(uint32_t count, uint32_t body) {
      return sizeof(Record) + goneBytes(count) + count + body;
    }
    size_t totalBytes() { return bytesFor(count, bodyBytes); }

    // The bytes of the members, uncompressed.
    uint32_t rawBytes() {
      uint32_t raw = 0;
      for (uint32_t i = 0; i < count; i++) {
        raw += Objects::classSize(classes()[i]);
      }
      return raw;
    }
  };

  static_assert(sizeof(Record) == 4);
  static_assert(maxMembers < 1 << 10 && Objects::classes <= 256);
  static_assert(maxCohortBytes + maxMembers * MemberIds::maxBytes < 1 << 19);


  // Records have IDs. An out HTE holds guardBase + id * 16, so the fault handler finds the
  // record from the HTE alone, and the address is in a PROT_NONE range.
  static constexpr uint64_t maxRecords = 1UL << 24;
  static uintptr_t guardBase = 0;
  static Record **recordTable = nullptr;
  static uint32_t recordNext = 1;
  static uint32_t recordFreeHead = 0;


  // A free table entry holds (next free ID << 1) | 1.
  static uint32_t newRecordId(Record *record) {
    uint32_t id;
    if (recordFreeHead != 0) {
      id = recordFreeHead;
      recordFreeHead = uint32_t(reinterpret_cast<uintptr_t>(recordTable[id]) >> 1);
    } else {
      if (recordNext == maxRecords) {
        fatal("the record table is full");
      }
      id = recordNext++;
    }
    recordTable[id] = record;
    return id;
  }


  static uint64_t outValue(uint32_t id) { return hteInvalid | hteOut | (guardBase + id * 16UL); }


  static uint32_t recordIdOf(uint64_t value) {
    return uint32_t((reinterpret_cast<uintptr_t>(addressOf(value)) - guardBase) / 16);
  }


  // With clean=on, the record of each clean object (resident, NO_WRITE set) and of each out
  // object, by HID; 0 if none. The record keeps such a member live.
  static uint32_t *recordOfHid = nullptr;


  // The ID of a live record, from the HTE of a member that is not gone.
  static uint32_t idOfRecord(Record *record) {
    MemberIds ids = record->ids();
    for (uint32_t i = 0; i < record->count; i++) {
      uint32_t hid = ids.next();
      if (record->isGone(i)) {
        continue;
      }
      uint32_t id = config.clean ? recordOfHid[hid] : recordIdOf(load(hteOf(hid)));
      if (recordTable[id] != record) {
        fatal("a member of a record does not name it");
      }
      return id;
    }
    fatal("a live record has no members");
  }


  // The memory of the store. Records up to 4 KB go to the log. Larger records, and all records
  // with arena=off, come from glibc.
  struct LogOwner {
    static size_t sizeOf(const void *block) { return recordOf(block)->totalBytes(); }

    static bool isLive(const void *block) { return recordOf(block)->encoding() != Encoding::Free; }

    static void moved(void *from, void *to) {
      recordTable[idOfRecord(recordOf(from))] = recordOf(to);
      stats.recordsMoved++;
    }

    static Record *recordOf(const void *block) {
      return static_cast<Record *>(const_cast<void *>(block));
    }
  };

  using RecordLog = StoreLog<LogOwner>;
  static RecordLog storeLog;


  static bool inLog(size_t bytes) { return config.arena && bytes <= RecordLog::maxBlock; }


  // The memory that a live record of `bytes` takes: its place in the log, or the glibc chunk (an
  // 8-byte header, 16-byte alignment, 32 bytes at least).
  static size_t footprint(size_t bytes) {
    if (inLog(bytes)) {
      return RecordLog::round(bytes);
    }
    size_t chunk = (bytes + 8 + 15) & ~size_t(15);
    return chunk < 32 ? 32 : chunk;
  }


  // This can move the other records of the log: a Record pointer from before the call is not valid
  // after it.
  static void *storeAllocate(size_t bytes) {
    if (!inLog(bytes)) {
      return __libc_malloc(bytes);
    }
    return storeLog.allocate(bytes, config.storeSlackPercent);
  }


  static void storeRelease(Record *record, size_t bytes) {
    if (!inLog(bytes)) {
      __libc_free(record);
      return;
    }
    record->encodingBits = uint32_t(Encoding::Free);
    storeLog.release(record);
  }


  static void freeRecord(uint32_t id) {
    Record *record = recordTable[id];
    size_t bytes = record->totalBytes();
    storeBytes -= footprint(bytes);
    recordsLive--;
    storeRelease(record, bytes);
    recordTable[id] = reinterpret_cast<Record *>((uintptr_t(recordFreeHead) << 1) | 1);
    recordFreeHead = id;
  }


  // The index of an HTE's member in a record, or -1 if there is none or it is gone.
  static int memberOf(Record *record, uint64_t *hte) {
    uint32_t hid = uint32_t(hidOf(hte));
    MemberIds ids = record->ids();
    for (uint32_t i = 0; i < record->count; i++) {
      if (ids.next() == hid && !record->isGone(i)) {
        return int(i);
      }
    }
    return -1;
  }


  // Remove an object from the record that holds a copy of it (clean=on).
  static void detach(uint64_t *hte) {
    uint64_t hid = hidOf(hte);
    uint32_t id = recordOfHid[hid];
    if (id == 0) {
      return;
    }
    recordOfHid[hid] = 0;
    Record *record = recordTable[id];
    int member = memberOf(record, hte);
    if (member >= 0) {
      record->setGone(uint32_t(member));
      if (record->isEmpty()) {
        freeRecord(id);
      }
    }
  }


  // Scratch buffers for the raw and compressed images, and the LZ4 state. Only the lock
  // holder uses them.
  static char rawImage[maxCohortBytes];
  static char packedImage[LZ4_COMPRESSBOUND(maxCohortBytes)];
  static LZ4_stream_t lz4State;
  static StoreDictionary dictionary;
  // The HIDs of the record that writeRecord packs, and of the one that readRecord read.
  static uint8_t packedIds[maxMembers * MemberIds::maxBytes];
  static uint32_t readIds[maxMembers];


  // Records below this size use the word codec with store=mixed.
  static constexpr uint32_t wordCodecLimit = 256;


  // Pack the raw image into packedImage, and return the packed size.
  static uint32_t packLz4(uint32_t raw) {
    // The fast reset does not clear the 16 KB hash table on each call; records are a few hundred
    // bytes, so a full clear would cost more than the compression.
    static bool lz4Ready = false;
    if (!lz4Ready) {
      LZ4_initStream(&lz4State, sizeof(lz4State));
      lz4Ready = true;
    }
    int packed = LZ4_compress_fast_extState_fastReset(&lz4State, rawImage, packedImage, raw,
                                                      sizeof(packedImage),
                                                      config.lz4Acceleration);
    if (packed <= 0) {
      fatal("LZ4 compression failed");
    }
    return packed;
  }


  static uint32_t packWords(const Cohort &cohort, uint32_t raw) {
    uint32_t hids[wordCodecLimit / 8];
    for (uint32_t i = 0; i < cohort.count; i++) {
      hids[i] = uint32_t(hidOf(cohort.members[i]));
    }
    return WordCodec::pack(hids, cohort.count, rawImage, raw, packedImage);
  }


  // Append the raw image of a cohort to the dump file (dump=PATH).
  static void dumpCohort(Cohort &cohort, uint64_t *values, uint32_t raw) {
    static uint32_t header[2 + 2 * maxMembers];
    header[0] = cohort.count;
    header[1] = raw;
    for (uint32_t i = 0; i < cohort.count; i++) {
      header[2 + 2 * i] = uint32_t(hidOf(cohort.members[i]));
      header[3 + 2 * i] = uint32_t(classAt(addressOf(values[i])));
    }
    size_t bytes = (2 + 2 * cohort.count) * sizeof(uint32_t);
    if (write(config.dump, header, bytes) != ssize_t(bytes) ||
        write(config.dump, rawImage, raw) != ssize_t(raw)) {
      fatal("cannot write the dump file");
    }
  }


  // Write the cohort's bytes into a new record.
  static Record *writeRecord(Cohort &cohort, uint64_t *values) {
    uint32_t raw = 0;
    for (uint32_t i = 0; i < cohort.count; i++) {
      void *data = addressOf(values[i]);
      size_t size = sizeAt(data);
      memcpy(rawImage + raw, data, size);
      raw += size;
    }

    if (config.dump >= 0) {
      dumpCohort(cohort, values, raw);
    }

    const char *payload = rawImage;
    uint32_t stored = raw;
    Encoding encoding = Encoding::Copy;
    if (config.store == StoreKind::Dict) {
      dictionary.collect(rawImage, raw);
    }
    if (config.store != StoreKind::Copy) {
      uint32_t packed;
      Encoding packedAs;
      if (dictionary.isReady()) {
        packed = uint32_t(dictionary.pack(rawImage, raw, packedImage, sizeof(packedImage),
                                          config.lz4Acceleration));
        packedAs = Encoding::Dictionary;
      } else if (config.store != StoreKind::Lz4 && raw < wordCodecLimit) {
        packed = packWords(cohort, raw);
        packedAs = Encoding::Words;
      } else {
        packed = packLz4(raw);
        packedAs = Encoding::Lz4;
      }
      if (packed != 0 && packed < raw) {
        payload = packedImage;
        stored = packed;
        encoding = packedAs;
      }
    }

    uint8_t *idsEnd = packedIds;
    uint32_t previous = 0;
    for (uint32_t i = 0; i < cohort.count; i++) {
      uint32_t hid = uint32_t(hidOf(cohort.members[i]));
      idsEnd = MemberIds::put(idsEnd, previous, hid);
      previous = hid;
    }
    uint32_t idBytes = uint32_t(idsEnd - packedIds);

    uint32_t body = idBytes + stored;
    auto *record = static_cast<Record *>(storeAllocate(Record::bytesFor(cohort.count, body)));
    if (record == nullptr) {
      fatal("the store is out of memory");
    }
    record->count = cohort.count;
    record->bodyBytes = body;
    record->encodingBits = uint32_t(encoding);
    memcpy(record->body(), packedIds, idBytes);
    memcpy(record->body() + idBytes, payload, stored);
    stats.storedBytesOut += stored;

    // The members start as not in the record; swapOut adds each one whose HTE it changes.
    for (uint32_t i = 0; i < cohort.count; i++) {
      record->setGone(i);
      record->classes()[i] = uint8_t(classAt(addressOf(values[i])));
    }
    return record;
  }


  // The object bytes of a record, decompressed if needed.
  static const char *readRecord(Record *record) {
    MemberIds ids = record->ids();
    for (uint32_t i = 0; i < record->count; i++) {
      readIds[i] = ids.next();
    }
    // The payload starts where the HIDs end.
    auto *payload = reinterpret_cast<const char *>(ids.in);
    uint32_t stored = record->bodyBytes - uint32_t(ids.in - record->body());

    switch (record->encoding()) {
      case Encoding::Copy:
        return payload;
      case Encoding::Words:
        WordCodec::unpack(readIds, payload, rawImage, record->rawBytes());
        break;
      case Encoding::Lz4: {
        int raw = LZ4_decompress_safe(payload, rawImage, int(stored), sizeof(rawImage));
        if (raw != int(record->rawBytes())) {
          fatal("LZ4 decompression failed");
        }
        break;
      }
      case Encoding::Dictionary:
        if (dictionary.unpack(payload, stored, rawImage, sizeof(rawImage)) !=
            int(record->rawBytes())) {
          fatal("LZ4 decompression with the dictionary failed");
        }
        break;
      case Encoding::Free:
        fatal("a swap-in reads a free record");
    }
    return rawImage;
  }



  //=========================
  // Swap out and swap in
  //=========================

  static alaska::RuntimeCache &cache() { return alaska::RuntimeAllocator::local(); }


  // Give an object slot back to its page. The mapping stays live.
  static void releaseSlot(void *data) {
    if (onCohortPage(data)) {
      removeFromCohortPage(data);
      return;
    }
    auto &objects = cache().objects;
    if (!objects.tryRelease(data)) {
      objects.releaseSlow(data);
    }
  }


  // An object that did not change since its swap-in leaves without a copy: its HTE points to
  // the record that still holds its bytes (clean=on). `cold` is its current HTE value.
  static void leaveClean(uint64_t *hte, uint64_t cold) {
    uint32_t id = recordOfHid[hidOf(hte)];
    if (!swap(hte, cold, outValue(id))) {
      stats.staleMembers++;
      return;
    }
    invalidate(hte);

    void *data = addressOf(cold);
    size_t size = sizeAt(data);
    releaseSlot(data);
    addResident(-int64_t(size));
    stats.objectsOut++;
    stats.cleanOut++;
    stats.bytesOut += size;
    evictedSinceCompaction += size;
  }


  // The cohort of the current swap-out and the HTE values of its members. Only the lock holder
  // uses them.
  static Cohort cohort;
  static uint64_t cohortValues[maxMembers];


  // Move the cohort of the last gather() to the store. Every member becomes cold before the copy,
  // so an access during the swap-out faults and its CAS wins; that member then stays resident.
  static void swapOutCohort() {
    uint64_t *values = cohortValues;
    uint64_t coldStart = timer();
    uint32_t kept = 0;
    bool marked = false;
    for (uint32_t i = 0; i < cohort.count; i++) {
      uint64_t *hte = cohort.members[i];
      uint64_t value = load(hte);
      if (!isLive(hte, value) || stateOf(value) == State::Out) {
        continue;
      }
      sampleUnused += (value & htePrefetched) != 0;
      if (stateOf(value) == State::Hot) {
        uint64_t cold = value | hteInvalid;
        if (!swap(hte, value, cold)) {
          continue;
        }
        invalidateLater(hte);
        marked = true;
        value = cold;
      }
      if (config.clean && recordOfHid[hidOf(hte)] != 0) {
        if (value & hteNoWrite) {
          leaveClean(hte, value);
          continue;
        }
        // Written since its swap-in: the old copy is stale.
        detach(hte);
      }
      cohort.members[kept] = hte;
      values[kept] = value & ~hteNoWrite;
      kept++;
    }
    cohort.count = kept;
    if (kept == 0) {
      return;
    }
    // The members that were hot are cold now: the copy below must not miss a write.
    if (marked) {
      fence();
    }

    uint64_t writeStart = timer();
    stats.coldCycles += writeStart - coldStart;
    Record *record = writeRecord(cohort, values);
    uint64_t outStart = timer();
    stats.writeCycles += outStart - writeStart;
    uint32_t id = newRecordId(record);
    uint64_t out = outValue(id);

    for (uint32_t i = 0; i < cohort.count; i++) {
      uint64_t *hte = cohort.members[i];
      if (!swap(hte, values[i], out)) {
        stats.staleMembers++;
        continue;
      }
      invalidateLater(hte);
      record->clearGone(i);
    }
    // No access may use an old translation once its slot is free.
    fence();
    uint64_t freeStart = timer();
    stats.outCycles += freeStart - outStart;

    for (uint32_t i = 0; i < cohort.count; i++) {
      if (record->isGone(i)) {
        continue;
      }
      uint64_t *hte = cohort.members[i];
      void *data = addressOf(values[i]);
      size_t size = sizeAt(data);
      releaseSlot(data);
      addResident(-int64_t(size));

      if (config.clean) {
        recordOfHid[hidOf(hte)] = id;
      }
      stats.objectsOut++;
      stats.bytesOut += size;
      evictedSinceCompaction += size;
    }

    stats.freeCycles += timer() - freeStart;
    stats.recordsOut++;
    storeBytes += footprint(record->totalBytes());
    recordsLive++;
    if (storeBytes > storePeak) {
      storePeak = storeBytes;
    }
    if (record->isEmpty()) {
      freeRecord(id);
    }
  }


  static void gatherTimed(uint64_t *victim) {
    uint64_t start = timer();
    gather(cohort, victim);
    stats.gatherCycles += timer() - start;
  }


  static void swapOut(uint64_t *victim) {
    gatherTimed(victim);
    swapOutCohort();
  }


  // The victims that wait (defer=N), oldest at `deferHead`. An entry names an HTE, not an object:
  // the object can be used, freed or evicted while it waits, so the state decides at the end.
  static uint64_t *deferRing[maxDeferred];
  static uint32_t deferHead = 0;
  static uint32_t deferCount = 0;


  // Swap out the oldest waiting victim that is still cold. Returns false if there is none.
  static bool evictDeferred() {
    while (deferCount > 0) {
      uint64_t *hte = deferRing[deferHead];
      deferHead = (deferHead + 1) % maxDeferred;
      deferCount--;
      uint64_t value = load(hte);
      if (isLive(hte, value) && stateOf(value) == State::Cold) {
        swapOut(hte);
        stats.deferredOut++;
        return true;
      }
    }
    return false;
  }


  // Find one victim with the hand and swap out its cohort. Returns false if a full turn of the
  // hand twice over finds no victim.
  static bool evictOne() {
    uint64_t limit = 2 * alloc::slabHighWater() * entriesPerSlab + 1;

    for (uint64_t step = 0; step < limit; step++) {
      stats.handSteps++;
      uint64_t *hte = advanceHand();
      if (hte == nullptr) {
        continue;
      }
      uint64_t value = load(hte);
      if (!isLive(hte, value)) {
        continue;
      }

      switch (stateOf(value)) {
        case State::Out:
          continue;

        case State::Hot:
          if (swap(hte, value, value | hteInvalid)) {
            invalidateLater(hte);
            stats.coldMarks++;
          }
          continue;

        case State::Cold:
          // A prefetched object gets one turn of the hand to show that the program uses it.
          if (value & htePrefetched) {
            sampleUnused += swap(hte, value, value & ~htePrefetched);
            continue;
          }
          gatherTimed(hte);
          if (cohort.count == 1 && config.defer != 0) {
            deferRing[(deferHead + deferCount) % maxDeferred] = hte;
            deferCount++;
            stats.deferred++;
            if (deferCount >= config.defer && evictDeferred()) {
              return true;
            }
            continue;
          }
          swapOutCohort();
          return true;
      }
    }

    if (evictDeferred()) {
      return true;
    }
    stats.evictFailures++;
    return false;
  }


  // The resident bytes at which an eviction stops. configure() sets it.
  static int64_t lowMark = 0;


  // Evict until `bytes` more fit under the low mark.
  static void makeSpace(int64_t bytes) {
    uint64_t start = timer();
    while (residentBytes() + bytes > lowMark) {
      if (!evictOne()) {
        break;
      }
    }
    stats.evictCycles += timer() - start;
  }


  // A slot in the size-class pages of the calling thread's cache.
  static void *allocateSized(uint64_t *hte, size_t cls) {
    auto &objects = cache().objects;
    auto *mapping = reinterpret_cast<MappingSlot *>(hte);
    void *data = objects.tryAllocate(cls, mapping);
    if (data == nullptr) {
      data = objects.refill(cls, mapping);
    }
    if (data == nullptr) {
      fatal("no memory for an object slot");
    }
    return data;
  }


  // The first use of an object on a staging page: move it to the Used page and make it hot.
  // `cold` is its HTE value. The object was cold since its swap-in, so no HTLB entry lets the
  // program write it during the copy. The caller holds the lock.
  static void promote(uint64_t *hte, uint64_t cold) {
    void *data = addressOf(cold);
    size_t cls = CohortPage::classOf(data);
    void *target = appendUsed(hte, cls, false);
    memcpy(target, data, Objects::classSize(cls));

    uint64_t hot = reinterpret_cast<uintptr_t>(target) | (cold & hteNoWrite);
    __atomic_store_n(hte, hot, __ATOMIC_RELEASE);
    invalidateLater(hte);
    fence();
    removeFromCohortPage(data);
    stats.promotions++;
    lastPlacement = programClock.time;
  }


  // Bring the record of `faulting` back. The faulting object becomes hot; the other members
  // are prefetches and become cold or hot (config.prefetchCold, isSample()). With clean=on, the record
  // stays: its members become clean, and members that are resident already stay as they are.
  static void swapIn(uint64_t *faulting, uint32_t id) {
    uint64_t start = timer();
    Record *record = recordTable[id];
    uint64_t readStart = timer();
    const char *image = readRecord(record);
    stats.readCycles += timer() - readStart;

    alaska::RuntimeCache::OwnerPolicy::attach(cache());

    bool prefetchCold = config.prefetchCold || isSample();
    size_t offset = 0;
    bool firstPlaced = true;
    for (uint32_t i = 0; i < record->count; i++) {
      uint8_t sizeClass = record->classes()[i];
      size_t size = Objects::classSize(sizeClass);
      const char *bytes = image + offset;
      offset += size;
      if (record->isGone(i)) {
        continue;
      }
      uint64_t *hte = hteOf(readIds[i]);
      if (config.clean && load(hte) != outValue(id)) {
        continue;
      }

      void *data;
      if (!config.placeCohort) {
        data = allocateSized(hte, sizeClass);
      } else if (!config.staging) {
        data = firstPlaced ? appendUsed(hte, sizeClass, true) : appendTo(Used, hte, sizeClass, false);
        firstPlaced = false;
      } else if (hte == faulting) {
        data = appendUsed(hte, sizeClass, true);
      } else {
        data = appendTo(Staging, hte, sizeClass, firstPlaced);
        firstPlaced = false;
      }
      memcpy(data, bytes, size);

      uint64_t value = reinterpret_cast<uintptr_t>(data);
      if (config.clean) {
        value |= hteNoWrite;
      }
      if (hte != faulting) {
        stats.prefetched++;
        if (prefetchCold) {
          value |= hteInvalid | htePrefetched;
        }
      }
      __atomic_store_n(hte, value, __ATOMIC_RELEASE);
      invalidateLater(hte);

      addResident(int64_t(size));
      stats.objectsIn++;
      stats.bytesIn += size;
    }

    // The retried access must see the new entries.
    fence();
    if (!config.clean) {
      freeRecord(id);
    }
    stats.swapInCycles += timer() - start;
    lastPlacement = programClock.time;
  }



  //=========================
  // Compaction
  //=========================

  // Eviction frees slots, but a page returns memory to the system only when it is empty.
  // Compaction moves the live objects of sparse pages to other pages and releases the sparse
  // pages. On Yukon the program never holds an object address, so a move needs only the HTE
  // update and an HTLB invalidation. Each object is cold while it moves: an access during the
  // copy faults, its CAS wins, and the move starts again.
  //
  // Compaction works on the pages of the calling thread's cache. It needs the SizedPage layout
  // to find the live objects of a page.

  // Move the object at `data` to the slot that `place(hte)` returns. It keeps its state.
  template <class Place>
  static void moveObject(uint64_t *hte, void *data, Place place) {
    size_t size = sizeAt(data);

    while (true) {
      uint64_t value = load(hte);
      if (!isLive(hte, value) || addressOf(value) != data) {
        // The program freed the object.
        return;
      }

      uint64_t cold = value | hteInvalid;
      if (stateOf(value) == State::Hot) {
        if (!swap(hte, value, cold)) {
          continue;
        }
        invalidate(hte);
      }

      void *target = place(hte);
      memcpy(target, data, size);

      uint64_t moved = (value & ~HTE_MASK_POINTER) | reinterpret_cast<uintptr_t>(target);
      if (swap(hte, cold, moved)) {
        invalidate(hte);
        stats.objectsMoved++;
        stats.bytesMoved += size;
        return;
      }
      releaseSlot(target);
    }
  }


#if !defined(ALASKA_PAGE_LAYOUT_PACKED)
  // Move the objects of `page` to the packed pages in address order, and release it. The order
  // and the groups of the objects stay the same.
  static void evacuateCohortPage(CohortPage *page) {
    if (config.cohortEvict) {
      void *data = page->first();
      while (data != nullptr) {
        uint64_t *hte = CohortPage::entryOf(data);
        uint64_t value = load(hte);
        // A prefetched object keeps its turn of the hand to show that the program uses it.
        if (stateOf(value) == State::Cold && !(value & htePrefetched)) {
          swapOut(hte);
          if (!onCohortPage(page)) {
            // The last object left, and the page with it.
            stats.pagesReleased++;
            return;
          }
        }
        data = page->after(data);
      }
    }

    Stream stream = page->staging ? PackedStaging : PackedUsed;
    int lastGroup = -1;
    void *data = page->first();
    while (data != nullptr) {
      void *following = page->after(data);
      int group = CohortPage::groupOf(data);
      size_t cls = CohortPage::classOf(data);
      moveObject(CohortPage::entryOf(data), data, [&](uint64_t *hte) {
        return appendTo(stream, hte, cls, group != lastGroup);
      });
      lastGroup = group;
      // The last object of the page releases it.
      removeFromCohortPage(data);
      data = following;
    }
    stats.pagesReleased++;
  }


  static bool isOpen(const CohortPage *page) {
    for (const CohortPage *open : openPages) {
      if (open == page) {
        return true;
      }
    }
    return false;
  }


  static uint64_t pageTarget() { return config.budgetBytes * (100 + config.slackPercent) / 100; }


  // Release the sparsest cohort pages while the object pages exceed their target. A cohort page
  // never reuses a hole, so new pages open all the time; this runs after each one that opens and
  // releases a few, so the page memory does not grow between two compactions.
  static void trimCohortPages() {
    constexpr uint32_t most = 8;
    if (openedSinceTrim == 0 || alloc::pagesInUse() * alloc::pageBytes <= pageTarget()) {
      return;
    }
    openedSinceTrim = 0;

    // The `most` sparsest pages below the limit, sparsest first.
    CohortPage *sparse[most];
    uint32_t count = 0;
    uint64_t limit = alloc::pageBytes * config.cohortPercent / 100;
    for (CohortPage *page = cohortPages; page; page = page->next) {
      if (page->liveBytes >= limit || isOpen(page)) {
        continue;
      }
      if (count == most && sparse[most - 1]->liveBytes <= page->liveBytes) {
        continue;
      }
      uint32_t slot = count < most ? count++ : most - 1;
      while (slot > 0 && sparse[slot - 1]->liveBytes > page->liveBytes) {
        sparse[slot] = sparse[slot - 1];
        slot--;
      }
      sparse[slot] = page;
    }

    for (uint32_t i = 0; i < count; i++) {
      if (alloc::pagesInUse() * alloc::pageBytes <= pageTarget()) {
        break;
      }
      evacuateCohortPage(sparse[i]);
    }
  }


  // The HTE of the live object in a SizedPage slot, or null if the slot is free.
  static uint64_t *liveSlot(uintptr_t slot) {
    auto owner = reinterpret_cast<uintptr_t>(reinterpret_cast<alloc::Slot *>(slot)->owner);
    if (!alloc::isReservedSlab(owner) || owner % sizeof(MappingSlot) != 0) {
      return nullptr;
    }
    auto *hte = reinterpret_cast<uint64_t *>(owner);
    uint64_t value = load(hte);
    uintptr_t object = slot + sizeof(alloc::Slot);
    if (!isLive(hte, value) || stateOf(value) == State::Out ||
        reinterpret_cast<uintptr_t>(addressOf(value)) != object) {
      return nullptr;
    }
    return hte;
  }


  // Move every live object off `page`. The page is not in its owner list any more, so no
  // allocation can choose it. With place=cohort, the objects go to a cohort page, which takes every
  // size class. Each one is a group of its own: that they were neighbors on a size-class page says
  // nothing about their use.
  static void evacuate(alloc::SizedPage *page) {
    uintptr_t stride = alloc::SizedPage::stride(page->sizeClass);
    for (uintptr_t slot = uintptr_t(page) + alloc::SizedPage::firstSlot; slot < page->cursor;
         slot += stride) {
      if (uint64_t *hte = liveSlot(slot)) {
        size_t cls = page->sizeClass;
        moveObject(hte, reinterpret_cast<void *>(slot + sizeof(alloc::Slot)),
                   [cls](uint64_t *entry) {
                     return config.placeCohort ? appendTo(PackedUsed, entry, cls, true)
                                               : allocateSized(entry, cls);
                   });
      }
    }
  }


  // The live bytes of a page, in slots.
  static uintptr_t liveBytes(alloc::SizedPage *page) {
    uintptr_t stride = alloc::SizedPage::stride(page->sizeClass);
    uintptr_t live = 0;
    for (uintptr_t slot = uintptr_t(page) + alloc::SizedPage::firstSlot; slot < page->cursor;
         slot += stride) {
      if (liveSlot(slot)) {
        live += stride;
      }
    }
    return live;
  }


  // Print the memory of both kinds of object pages, and how much of it the slots of live objects
  // take. The rest is free slots, holes, and the unused ends of pages.
  static void printPages(const char *prefix) {
    uint64_t sized = 0, sizedLive = 0, cohort = 0, cohortLive = 0, classes = 0;
    for (uint32_t cls = 0; cls < Objects::classes; cls++) {
      classes += cache().objects.owned[cls] != nullptr;
      for (auto *page = cache().objects.owned[cls]; page; page = page->nextOwned) {
        sized += alloc::pageBytes;
        sizedLive += liveBytes(page);
      }
    }
    for (CohortPage *page = cohortPages; page; page = page->next) {
      cohort += alloc::pageBytes;
      cohortLive += page->liveBytes;
    }
    alaska::printf("%s_SIZED_BYTES=%lu\n", prefix, (unsigned long)sized);
    alaska::printf("%s_SIZED_LIVE=%lu\n", prefix, (unsigned long)sizedLive);
    alaska::printf("%s_SIZED_CLASSES=%lu\n", prefix, (unsigned long)classes);
    alaska::printf("%s_COHORT_BYTES=%lu\n", prefix, (unsigned long)cohort);
    alaska::printf("%s_COHORT_LIVE=%lu\n", prefix, (unsigned long)cohortLive);
  }


  // A page that compaction can release.
  struct Candidate {
    alloc::SizedPage *page;
    uint32_t live;
    uint32_t sizeClass;
  };

  static constexpr uint32_t maxCandidates = 1 << 16;
  static Candidate candidates[maxCandidates];


  static int byLiveBytes(const void *a, const void *b) {
    uint32_t x = static_cast<const Candidate *>(a)->live;
    uint32_t y = static_cast<const Candidate *>(b)->live;
    return (x > y) - (x < y);
  }


  static void unlinkPage(alloc::SizedPage *page, uint32_t cls) {
    auto &objects = cache().objects;
    alloc::SizedPage **link = &objects.owned[cls];
    while (*link && *link != page) {
      link = &(*link)->nextOwned;
    }
    if (*link) {
      *link = page->nextOwned;
    }
  }


  // Release the sparsest pages of the calling thread's cache until the object pages fit the
  // budget plus the slack. A page is a candidate if its live bytes are below compact_pct
  // percent of the page. Without cohort pages, the free slots of the pages that stay must hold the
  // live objects of the released pages, per size class, and the active pages stay. With them, the
  // active pages can go too: a program that is done with its load keeps one almost empty page in
  // each of its classes.
  static void compact() {
    auto &objects = cache().objects;
    uint64_t target = pageTarget();
    uint64_t pageMemory = alloc::pagesInUse() * alloc::pageBytes;
    if (pageMemory <= target) {
      return;
    }
    stats.compactions++;

    // The free slot bytes of each class, in the pages that stay.
    static uint64_t spare[Objects::classes];
    uint32_t count = 0;
    for (uint32_t cls = 0; cls < Objects::classes; cls++) {
      spare[cls] = 0;
      for (auto *page = objects.owned[cls]; page; page = page->nextOwned) {
        uintptr_t live = liveBytes(page);
        uintptr_t capacity = alloc::pageBytes - alloc::SizedPage::firstSlot;
        spare[cls] += capacity - live;
        if ((config.placeCohort || page != objects.active[cls]) && count < maxCandidates &&
            live * 100 < alloc::pageBytes * config.compactPercent) {
          candidates[count++] = {page, uint32_t(live), cls};
        }
      }
    }
    qsort(candidates, count, sizeof(Candidate), byLiveBytes);

    // Choose the pages first, then unlink all of them, and only then move objects: a move can
    // refill the active page of a class from the owner list, and a page that is still in the
    // list could become active and then be released while the cache allocates from it.
    uint32_t chosen = 0;
    uint64_t remaining = pageMemory;
    for (uint32_t i = 0; i < count && remaining > target; i++) {
      Candidate victim = candidates[i];
      uintptr_t capacity = alloc::pageBytes - alloc::SizedPage::firstSlot;
      // Releasing the page removes its free slots, and its objects need free slots elsewhere.
      uint64_t needed = (capacity - victim.live) + victim.live;
      if (!config.placeCohort) {
        if (spare[victim.sizeClass] < needed) {
          continue;
        }
        spare[victim.sizeClass] -= needed;
      }
      candidates[chosen++] = victim;
      remaining -= alloc::pageBytes;
    }

    for (uint32_t i = 0; i < chosen; i++) {
      unlinkPage(candidates[i].page, candidates[i].sizeClass);
      if (objects.active[candidates[i].sizeClass] == candidates[i].page) {
        objects.active[candidates[i].sizeClass] = nullptr;
      }
    }
    for (uint32_t i = 0; i < chosen; i++) {
      Candidate &victim = candidates[i];
      evacuate(victim.page);
      if (objects.active[victim.sizeClass] == victim.page) {
        fatal("compaction would release an active page");
      }
      alloc::releasePage(victim.page);
      stats.pagesReleased++;
    }
  }


  static void maybeCompact() {
    if (!config.compact) {
      return;
    }
    uint64_t start = timer();
    uint64_t objectsBefore = stats.objectsOut;
    trimCohortPages();
    stats.trimCycles += timer() - start;
    stats.trimObjectsOut += stats.objectsOut - objectsBefore;
    uint64_t interval = config.budgetBytes * config.compactEveryPercent / 100 * compactBackoff;
    uint64_t growth = config.budgetBytes * config.compactGrowthPercent / 100;
    bool grew = growth != 0 && alloc::pagesInUse() * alloc::pageBytes > compactedBytes + growth;
    if (evictedSinceCompaction < interval && !grew) {
      stats.compactCycles += timer() - start;
      return;
    }
    evictedSinceCompaction = 0;
    uint64_t pages = alloc::pagesInUse();
    uint64_t released = stats.pagesReleased;
    compact();
    released = stats.pagesReleased - released;
    compactedBytes = alloc::pagesInUse() * alloc::pageBytes;
    if (released * 50 >= pages) {
      compactBackoff = 1;
    } else if (compactBackoff < 4) {
      compactBackoff *= 2;
    }
    stats.compactCycles += timer() - start;
  }
#else
  static void maybeCompact() {}
#endif



  //=========================
  // Entry points
  //=========================

  // The places in the program that cause major faults (fault_sites=on). A full table counts the
  // other places in `missed`. Faults of several threads at a time can mix up their places.
  struct FaultSites {
    struct Site {
      uint64_t pc;
      uint64_t ra;
      uint64_t count;
    };
    static constexpr uint32_t size = 4096;

    Site sites[size];
    uint64_t missed;
    uint64_t pc;  // the access that the handler works on
    uint64_t ra;


    void count() {
      uint32_t start = uint32_t(((pc ^ (ra << 7)) * 0x9e3779b97f4a7c15ull) >> 52);
      for (uint32_t i = 0; i < 64; i++) {
        Site &site = sites[(start + i) % size];
        if (site.count == 0) {
          site = {pc, ra, 0};
        }
        if (site.pc == pc && site.ra == ra) {
          site.count++;
          return;
        }
      }
      missed++;
    }


    // Print the `most` sites with the most faults, and forget all of them.
    void print(const char *prefix, uint32_t most) {
      for (uint32_t rank = 0; rank < most; rank++) {
        Site *top = &sites[0];
        for (Site &site : sites) {
          if (site.count > top->count) {
            top = &site;
          }
        }
        if (top->count == 0) {
          break;
        }
        alaska::printf("%s_FAULT_SITE=%p ra %p count %lu\n", prefix, (void *)top->pc,
                       (void *)top->ra, (unsigned long)top->count);
        top->count = 0;
      }
      alaska::printf("%s_FAULT_SITES_MISSED=%lu\n", prefix, (unsigned long)missed);
      clear();
    }


    void clear() {
      memset(sites, 0, sizeof(sites));
      missed = 0;
    }
  };
  static FaultSites faultSites;
  bool countsFaultSites = false;


  void faultAt(uint64_t pc, uint64_t ra) {
    faultSites.pc = pc;
    faultSites.ra = ra;
  }


  bool configure(const char *spec) {
    config = Config{};
    compactBackoff = 1;
    compactedBytes = 0;
    if (!parseConfig(spec)) {
      return false;
    }
    dictionary.reset(config.dictSampleBytes);
    faultSites.clear();
    countsFaultSites = config.faultSites;
    if (config.budgetBytes == 0) {
      active = false;
      return true;
    }

    lowMark = int64_t(config.budgetBytes * config.lowPercent / 100);
    groupLimit = config.cohortMax;
    sampleUsed = 0;
    sampleUnused = 0;

    if (guardBase == 0) {
      void *guard = mmap(nullptr, maxRecords * 16, PROT_NONE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
      void *table = mmap(nullptr, maxRecords * sizeof(Record *), PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
      if (guard == MAP_FAILED || table == MAP_FAILED) {
        fatal("cannot reserve the guard range and the record table");
      }
      guardBase = reinterpret_cast<uintptr_t>(guard);
      recordTable = static_cast<Record **>(table);
    }
    if (config.clean && recordOfHid == nullptr) {
      // One entry per HID of the slab range.
      size_t bytes = (alloc::slabLimit - alloc::slabBase) / sizeof(MappingSlot) * sizeof(uint32_t);
      void *side = mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
      if (side == MAP_FAILED) {
        fatal("cannot reserve the record side table");
      }
      recordOfHid = static_cast<uint32_t *>(side);
    }
    active = true;
    return true;
  }


  void init(const char *variable) {
    const char *spec = getenv(variable);
    if (spec == nullptr || *spec == '\0') {
      return;
    }
    if (!configure(spec)) {
      exit(2);
    }
  }


  void reserve(size_t bytes) {
    int64_t now = addResident(int64_t(bytes));
    if (now <= int64_t(config.budgetBytes)) {
      return;
    }

    lock();
    // The new object is not live yet, so the eviction cannot choose it.
    programClock.stop();
    makeSpace(0);
    maybeCompact();
    programClock.start();
    unlock();
  }


  bool release(void *handle) {
    auto *hte = reinterpret_cast<uint64_t *>(alaska::Mapping::from_handle(handle));
    uint64_t value = load(hte);
    if (stateOf(value) != State::Out && !onCohortPage(addressOf(value))) {
      size_t size = Objects::usableSize(addressOf(value));
      addResident(-int64_t(size));
      if (config.clean && recordOfHid[hidOf(hte)] != 0) {
        lock();
        detach(hte);
        unlock();
      }
      return false;
    }

    lock();
    value = load(hte);
    if (stateOf(value) != State::Out && onCohortPage(addressOf(value))) {
      // The allocator does not know cohort pages, so the VM frees the slot and the mapping.
      void *data = addressOf(value);
      addResident(-int64_t(sizeAt(data)));
      if (config.clean) {
        detach(hte);
      }
      removeFromCohortPage(data);
      cache().handles.release(reinterpret_cast<MappingSlot *>(hte));
      unlock();
      return true;
    }
    if (stateOf(value) != State::Out) {
      // A swap-in ran between the two loads.
      unlock();
      size_t size = Objects::usableSize(addressOf(value));
      addResident(-int64_t(size));
      return false;
    }

    uint32_t id = recordIdOf(value);
    Record *record = recordTable[id];
    int member = memberOf(record, hte);
    if (member < 0) {
      fatal("an out handle is not in its record");
    }
    record->setGone(uint32_t(member));
    if (record->isEmpty()) {
      freeRecord(id);
    }
    if (config.clean) {
      recordOfHid[hidOf(hte)] = 0;
    }
    stats.outFrees++;

    // The mapping goes back to the handle policy; there is no slot to free.
    cache().handles.release(reinterpret_cast<MappingSlot *>(hte));
    unlock();
    return true;
  }


  void *resident(void *handle) {
    auto *hte = reinterpret_cast<uint64_t *>(alaska::Mapping::from_handle(handle));
    uint64_t value = load(hte);
    if (stateOf(value) == State::Out) {
      lock();
      value = load(hte);
      if (stateOf(value) == State::Out) {
        stats.explicitSwapIns++;
        swapIn(hte, recordIdOf(value));
        value = load(hte);
      }
      unlock();
    }
    return static_cast<char *>(addressOf(value)) + alaska::Mapping::offset_from_handle(handle);
  }


  size_t usableSize(void *handle) {
    auto *hte = reinterpret_cast<uint64_t *>(alaska::Mapping::from_handle(handle));
    uint64_t value = load(hte);
    if (stateOf(value) != State::Out) {
      // An object never changes its size class. If the object did not move while this read its
      // header, the header was the right one.
      size_t resident = sizeAt(addressOf(value));
      if (addressOf(load(after(resident, hte))) == addressOf(value)) {
        return resident;
      }
    }

    // Under the lock, no other thread can bring the object back or move it.
    lock();
    stats.lockedSizes++;
    value = load(hte);
    size_t size;
    if (stateOf(value) == State::Out) {
      Record *record = recordTable[recordIdOf(value)];
      int member = memberOf(record, hte);
      if (member < 0) {
        fatal("an out handle is not in its record");
      }
      size = Objects::classSize(record->classes()[member]);
    } else {
      size = sizeAt(addressOf(value));
    }
    unlock();
    return size;
  }


  bool handleFault(uint64_t hid) {
    if (!active || holding) {
      return false;
    }
    uint64_t *hte = hteOf(hid);
    if (!alloc::isReservedSlab(reinterpret_cast<uintptr_t>(hte))) {
      return false;
    }

    while (true) {
      uint64_t value = load(hte);
      if (!isLive(hte, value)) {
        return false;
      }

      switch (stateOf(value)) {
        case State::Hot:
          // The first write to a clean object (clean=on). The record keeps the old copy until
          // an eviction or a free detaches the object.
          if (value & hteNoWrite) {
            if (!swap(hte, value, value & ~hteNoWrite)) {
              continue;
            }
            invalidate(hte);
            count(stats.writeFaults, 1);
            return true;
          }
          // Another thread fixed the entry first. The HTLB may still hold the invalid entry.
          invalidate(hte);
          return true;

        case State::Cold: {
          uint64_t start = timer();
          if (onCohortPage(addressOf(value)) && CohortPage::of(addressOf(value))->staging) {
            lock();
            if (load(hte) != value) {
              unlock();
              continue;
            }
            programClock.stop();
            promote(hte, value);
            programClock.start();
            stats.promoteCycles += timer() - start;
            unlock();
          } else {
            if (!swap(hte, value, value & ~(hteInvalid | htePrefetched))) {
              continue;
            }
            invalidate(hte);
          }
          count(stats.minorFaults, 1);
          if (value & htePrefetched) {
            count(stats.prefetchUsed, 1);
            count(sampleUsed, 1);
          }
          count(stats.minorCycles, timer() - start);
          return true;
        }

        case State::Out:
          lock();
          value = load(hte);
          if (stateOf(value) == State::Out) {
            uint32_t id = recordIdOf(value);
            stats.majorFaults++;
            if (countsFaultSites) {
              faultSites.count();
            }
            programClock.stop();
            if (config.faultDelay) {
              uint64_t until = now() + config.faultDelay;
              while (now() < until) {
              }
            }
            makeSpace(recordTable[id]->rawBytes());
            swapIn(hte, id);
            if (config.adapt) {
              adaptGroupLimit();
            }
            maybeCompact();
            programClock.start();
          }
          unlock();
          return true;
      }
    }
  }



  //=========================
  // Counters
  //=========================

  static uint32_t markedGroupLimit = 0;


  void mark() {
    marked = stats;
    markedGroupLimit = groupLimit;
    faultSites.clear();
  }


  Snapshot snapshot() {
    Snapshot out{};
    out.minorFaults = stats.minorFaults;
    out.prefetchUsed = stats.prefetchUsed;
    out.groupLimit = groupLimit;
    out.majorFaults = stats.majorFaults;
    out.objectsOut = stats.objectsOut;
    out.recordsOut = stats.recordsOut;
    out.objectsIn = stats.objectsIn;
    out.prefetched = stats.prefetched;
    out.outFrees = stats.outFrees;
    out.promotions = stats.promotions;
    out.cleanOut = stats.cleanOut;
    out.writeFaults = stats.writeFaults;
    out.residentBytes = residentBytes();
    out.storeBytes = storeBytes;
    out.storeMemory = storeLog.memory();
    out.recordsMoved = stats.recordsMoved;
    return out;
  }


  void printStats(const char *prefix, bool sinceMark) {
    const Stats &base = sinceMark ? marked : Stats{};

#define VM_PRINT(name, field) \
  alaska::printf("%s_" name "=%lu\n", prefix, (unsigned long)(stats.field - base.field))
    VM_PRINT("MINOR_FAULTS", minorFaults);
    VM_PRINT("PREFETCH_USED", prefetchUsed);
    VM_PRINT("LIMIT_CHANGES", limitChanges);
    VM_PRINT("MAJOR_FAULTS", majorFaults);
    VM_PRINT("HAND_STEPS", handSteps);
    VM_PRINT("COLD_MARKS", coldMarks);
    VM_PRINT("EVICT_FAILURES", evictFailures);
    VM_PRINT("DEFERRED", deferred);
    VM_PRINT("DEFERRED_OUT", deferredOut);
    VM_PRINT("OBJECTS_WALKED", objectsWalked);
    VM_PRINT("RECORDS_OUT", recordsOut);
    VM_PRINT("OBJECTS_OUT", objectsOut);
    VM_PRINT("BYTES_OUT", bytesOut);
    VM_PRINT("STORED_BYTES_OUT", storedBytesOut);
    VM_PRINT("STALE_MEMBERS", staleMembers);
    VM_PRINT("OBJECTS_IN", objectsIn);
    VM_PRINT("BYTES_IN", bytesIn);
    VM_PRINT("PREFETCHED", prefetched);
    VM_PRINT("OUT_FREES", outFrees);
    VM_PRINT("EXPLICIT_SWAP_INS", explicitSwapIns);
    VM_PRINT("COMPACTIONS", compactions);
    VM_PRINT("PAGES_RELEASED", pagesReleased);
    VM_PRINT("OBJECTS_MOVED", objectsMoved);
    VM_PRINT("BYTES_MOVED", bytesMoved);
    VM_PRINT("PROMOTIONS", promotions);
    VM_PRINT("GROUPS", groups);
    VM_PRINT("CLEAN_OUT", cleanOut);
    VM_PRINT("WRITE_FAULTS", writeFaults);
    VM_PRINT("EVICT_CYCLES", evictCycles);
    VM_PRINT("SWAP_IN_CYCLES", swapInCycles);
    VM_PRINT("COMPACT_CYCLES", compactCycles);
    VM_PRINT("GATHER_CYCLES", gatherCycles);
    VM_PRINT("WRITE_CYCLES", writeCycles);
    VM_PRINT("READ_CYCLES", readCycles);
    VM_PRINT("COLD_CYCLES", coldCycles);
    VM_PRINT("OUT_CYCLES", outCycles);
    VM_PRINT("FREE_CYCLES", freeCycles);
    VM_PRINT("TRIM_CYCLES", trimCycles);
    VM_PRINT("TRIM_OBJECTS_OUT", trimObjectsOut);
    VM_PRINT("MINOR_CYCLES", minorCycles);
    VM_PRINT("PROMOTE_CYCLES", promoteCycles);
    VM_PRINT("LOCKED_SIZES", lockedSizes);
    VM_PRINT("RECORDS_MOVED", recordsMoved);
#undef VM_PRINT

    static const char *const stores[] = {"copy", "lz4", "mixed", "dict"};
    static const char *const cohorts[] = {"object", "page", "reach", "near"};
    alaska::printf("%s_BUDGET_KB=%lu\n", prefix, (unsigned long)(config.budgetBytes / 1024));
    alaska::printf("%s_COHORT=%s\n", prefix, cohorts[int(config.cohort)]);
    alaska::printf("%s_COHORT_MAX=%u\n", prefix, config.cohortMax);
    alaska::printf("%s_DEFER=%u\n", prefix, config.defer);
    alaska::printf("%s_PLACE=%s\n", prefix, config.placeCohort ? "cohort" : "sized");
    alaska::printf("%s_STAGING=%s\n", prefix, config.staging ? "on" : "off");
    alaska::printf("%s_COHORT_PCT=%lu\n", prefix, (unsigned long)config.cohortPercent);
    alaska::printf("%s_COHORT_EVICT=%s\n", prefix, config.cohortEvict ? "on" : "off");
    alaska::printf("%s_PAUSE=%lu\n", prefix, (unsigned long)config.pause);
    alaska::printf("%s_REJOIN=%s\n", prefix, config.rejoin ? "on" : "off");
    alaska::printf("%s_ADAPT=%s\n", prefix, config.adapt ? "on" : "off");
    alaska::printf("%s_GROUP_LIMIT=%u\n", prefix, groupLimit);
    alaska::printf("%s_GROUP_LIMIT_AT_MARK=%u\n", prefix, markedGroupLimit);
    alaska::printf("%s_COHORT_PAGES=%lu\n", prefix, (unsigned long)cohortPageCount);
    alaska::printf("%s_STORE=%s\n", prefix, stores[int(config.store)]);
    alaska::printf("%s_DICTIONARY=%d\n", prefix, int(dictionary.isReady()));
    alaska::printf("%s_LZ4_ACCEL=%d\n", prefix, config.lz4Acceleration);
    alaska::printf("%s_LZ4_TABLE_BYTES=%d\n", prefix, 1 << LZ4_MEMORY_USAGE);
    alaska::printf("%s_PREFETCH=%s\n", prefix, config.prefetchCold ? "cold" : "hot");
    alaska::printf("%s_TIMERS=%s\n", prefix, config.timers ? "on" : "off");
    if (config.faultSites) {
      faultSites.print(prefix, 40);
    }
    alaska::printf("%s_RESIDENT_BYTES=%ld\n", prefix, (long)residentBytes());
    alaska::printf("%s_STORE_BYTES=%lu\n", prefix, (unsigned long)storeBytes);
    alaska::printf("%s_STORE_MEMORY=%lu\n", prefix, (unsigned long)storeLog.memory());
    alaska::printf("%s_STORE_PEAK=%lu\n", prefix, (unsigned long)storePeak);
    alaska::printf("%s_PAGE_BYTES=%lu\n", prefix,
                   (unsigned long)(alloc::pagesInUse() * alloc::pageBytes));
#if !defined(ALASKA_PAGE_LAYOUT_PACKED)
    printPages(prefix);
#endif
    alaska::printf("%s_COMPACT=%s\n", prefix, config.compact ? "on" : "off");
    alaska::printf("%s_CLEAN=%s\n", prefix, config.clean ? "on" : "off");
    alaska::printf("%s_FAULT_DELAY=%lu\n", prefix, (unsigned long)config.faultDelay);
    alaska::printf("%s_ARENA=%s\n", prefix, config.arena ? "on" : "off");
    alaska::printf("%s_RECORDS_LIVE=%lu\n", prefix, (unsigned long)recordsLive);
  }

}  // namespace alaska::vm
