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

// Handle fault injection, for libyukon only. Live mappings are marked invalid (HTE bit 63) and
// their HIDs invalidated in the HTLB, so the next access to each one is a handle fault. The
// fault handler clears the bit, invalidates the HID again and returns to the access, which runs
// again. Two ways to mark, which can be combined:
//   mark_pct=P  at the start of the region, mark each live mapping with probability P percent.
//               Each marked mapping faults on its first access in the region.
//   period_us, batch  an injector thread marks `batch` random live mappings every `period_us`
//               during the region. This is the default when mark_pct is not given.
//
// YUKON_HFAULT=route=R,mark_pct=P,period_us=P,batch=B,seed=S turns it on (any key can be left
// out):
//   route=kbe  the thread that starts the region of interest gets the faults as kernel bypass
//              exceptions (/dev/kernel-bypass); other threads get SIGSEGV.
//   route=sig  every thread gets SIGSEGV.
//   route=dry  the injector does the same work but does not set the bit: no faults. This
//              measures the cost of the injector thread alone.
//   period_us  the injector sleeps this long between rounds (default 1000).
//   batch      mappings that each round marks (default 1).
//   seed       seed of the random choice of mappings (default 1).
//   mark_pct   percent of the live mappings to mark at the start of the region (0 to 100).
//
// The injector runs only inside the region of interest (yukon_change_roi). At its end the
// library clears the bit in every mapping that is still marked, and prints YUKON_HFAULT_*
// counters. The program can install its own SIGSEGV handler after this library loads, so the
// start of the region installs the handler again. For a fault that it did not inject, the
// handler puts the previous action back and returns: the access faults again and goes there.

#pragma once

#include <alaska/alaska.hpp>
#include <alaska/alloc/Region.hpp>
#include <alaska/alloc/SlabHandles.hpp>
#include <alaska/util/Logger.hpp>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#if !defined(__riscv) || defined(ALASKA_YUKON_NO_HARDWARE)
#error "hfault.h needs the Yukon hardware"
#endif

#define YUKON_HTE_INVALID (1UL << 63)

// /dev/kernel-bypass (linux drivers/firesim/kernel-bypass/ioctl.h)
struct yukon_kbe_delegate {
  uint32_t en_flag;
  uint64_t trap_mask;
};
#define YUKON_KBE_INSTALL_TARGET _IOW('F', 0x31, unsigned long)
#define YUKON_KBE_DELEGATE _IOW('F', 0x32, struct yukon_kbe_delegate *)
#define YUKON_CAUSE_HANDLE_FAULT 26

// Handle faults that the KBE handler fixed. Only the handler writes it.
extern "C" __attribute__((visibility("hidden"))) volatile uint64_t yukon_hfault_kbe_faults;
volatile uint64_t yukon_hfault_kbe_faults = 0;

// The KBE handler. The core enters it in U-mode at starget with every register live, so it
// saves the registers it uses. utval bits 61:32 are the HID; the mapping of HID h is at
// slabBase + 8 * h. The handler clears bit 63 of the mapping with an atomic AND, then stores
// command 1 (INVALIDATE) to the control handle of h, and returns to the access with URET.
static_assert(alaska::alloc::slabBase == (1UL << 34), "the KBE handler assumes slabBase");
asm(".option push\n"
    ".option norvc\n"
    ".text\n"
    ".align 2\n"
    ".globl yukon_hfault_kbe_entry\n"
    ".hidden yukon_hfault_kbe_entry\n"
    "yukon_hfault_kbe_entry:\n"
    "  addi sp, sp, -32\n"
    "  sd t0, 0(sp)\n"
    "  sd t1, 8(sp)\n"
    "  sd t2, 16(sp)\n"
    "  csrr t0, 0x843\n"  // utval
    "  slli t0, t0, 2\n"
    "  srli t0, t0, 34\n"  // t0 = HID
    "  li t1, 1\n"
    "  slli t1, t1, 34\n"
    "  slli t2, t0, 3\n"
    "  add t1, t1, t2\n"  // t1 = mapping
    "  li t2, -1\n"
    "  srli t2, t2, 1\n"
    "  amoand.d zero, t2, (t1)\n"
    "  fence rw, rw\n"
    "  li t1, 3\n"
    "  slli t1, t1, 62\n"
    "  slli t2, t0, 32\n"
    "  or t1, t1, t2\n"
    "  ori t1, t1, 8\n"
    "  sd zero, 0(t1)\n"
    "  fence rw, rw\n"
    "  lla t1, yukon_hfault_kbe_faults\n"
    "  ld t2, 0(t1)\n"
    "  addi t2, t2, 1\n"
    "  sd t2, 0(t1)\n"
    "  ld t0, 0(sp)\n"
    "  ld t1, 8(sp)\n"
    "  ld t2, 16(sp)\n"
    "  addi sp, sp, 32\n"
    "  .word 0x00200073\n"  // uret
    ".option pop\n");
extern "C" void yukon_hfault_kbe_entry(void);


namespace yukon_hfault {

  enum class Route { Off, Kbe, Sig, Dry };

  struct Config {
    Route route = Route::Off;
    uint64_t periodUs = 1000;
    uint64_t batch = 1;
    uint64_t seed = 1;
    double markPct = -1;  // negative: no marking at the start
    bool thread = true;   // run the injector thread
  };

  static Config config;
  static int kbeDevice = -1;
  static pthread_t injector;
  static volatile int running = 0;

  // Counters. The injector thread writes the first three, signal handlers the last.
  static uint64_t rounds = 0;
  static uint64_t injected = 0;
  static uint64_t misses = 0;
  static volatile uint64_t signalFaults = 0;
  static uint64_t cleared = 0;
  static struct sigaction previousAction;


  // Parse YUKON_HFAULT. Returns false if it is not set; exits on a bad value.
  static bool parse(Config &out) {
    const char *spec = getenv("YUKON_HFAULT");
    if (spec == nullptr || *spec == '\0') return false;

    char buffer[256];
    strncpy(buffer, spec, sizeof(buffer) - 1);
    buffer[sizeof(buffer) - 1] = '\0';

    bool threadKey = false;
    char *save = nullptr;
    for (char *item = strtok_r(buffer, ",", &save); item; item = strtok_r(nullptr, ",", &save)) {
      char *value = strchr(item, '=');
      if (value == nullptr) {
        alaska::printf("YUKON_HFAULT: '%s' has no value\n", item);
        exit(2);
      }
      *value++ = '\0';
      if (strcmp(item, "route") == 0) {
        if (strcmp(value, "kbe") == 0) out.route = Route::Kbe;
        else if (strcmp(value, "sig") == 0) out.route = Route::Sig;
        else if (strcmp(value, "dry") == 0) out.route = Route::Dry;
        else {
          alaska::printf("YUKON_HFAULT: unknown route '%s'\n", value);
          exit(2);
        }
      } else if (strcmp(item, "period_us") == 0) {
        out.periodUs = strtoull(value, nullptr, 0);
        threadKey = true;
      } else if (strcmp(item, "batch") == 0) {
        out.batch = strtoull(value, nullptr, 0);
        threadKey = true;
      } else if (strcmp(item, "mark_pct") == 0) {
        out.markPct = strtod(value, nullptr);
        if (!(out.markPct >= 0 && out.markPct <= 100)) {
          alaska::printf("YUKON_HFAULT: mark_pct must be in [0, 100]\n");
          exit(2);
        }
      } else if (strcmp(item, "seed") == 0) {
        out.seed = strtoull(value, nullptr, 0);
      } else {
        alaska::printf("YUKON_HFAULT: unknown key '%s'\n", item);
        exit(2);
      }
    }
    if (out.route == Route::Off) out.route = Route::Kbe;
    out.thread = out.markPct < 0 || threadKey;
    if (out.periodUs == 0 || out.batch == 0) {
      alaska::printf("YUKON_HFAULT: period_us and batch must be > 0\n");
      exit(2);
    }
    return true;
  }


  static inline uint64_t nextRandom(uint64_t &state) {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
  }


  // Pick a random live mapping and mark it invalid (dry: write back the same value). Returns
  // false if no live mapping was found in a bounded number of tries.
  static bool markOne(uint64_t &state) {
    using namespace alaska::alloc;
    constexpr uintptr_t slots = slabBytes / sizeof(MappingSlot);
    constexpr uintptr_t first = (sizeof(Slab) + sizeof(MappingSlot) - 1) / sizeof(MappingSlot);

    for (int attempt = 0; attempt < 64; attempt++) {
      uintptr_t slabs = slabHighWater();
      if (slabs == 0) return false;
      uintptr_t slab = slabBase + (nextRandom(state) % slabs) * slabBytes;
      if (!isReservedSlab(slab)) continue;

      uintptr_t address = slab + (first + nextRandom(state) % (slots - first)) * sizeof(MappingSlot);
      auto *word = reinterpret_cast<uint64_t *>(address);
      uint64_t value = __atomic_load_n(word, __ATOMIC_RELAXED);
      // Unused, already marked, or free: a free mapping links to a slot in its own slab.
      if (value == 0 || (value & YUKON_HTE_INVALID) != 0) continue;
      if ((value & ~(slabBytes - 1)) == slab) continue;

      uint64_t marked = config.route == Route::Dry ? value : (value | YUKON_HTE_INVALID);
      // The CAS fails if the program freed or changed the mapping since the load.
      if (!__atomic_compare_exchange_n(word, &value, marked, false, __ATOMIC_ACQ_REL,
                                       __ATOMIC_RELAXED)) {
        continue;
      }
      reinterpret_cast<alaska::Mapping *>(address)->invalidate();
      return true;
    }
    return false;
  }


  static uint64_t live = 0;
  static uint64_t markedAtStart = 0;
  static bool active = false;


  // Mark each live mapping with probability config.markPct percent (dry: select it but do not
  // set the bit), and invalidate each selected HID. The program is in the middle of its run,
  // so a mapping can change between the load and the CAS; the CAS then skips it.
  static void markAtStart(void) {
    using namespace alaska::alloc;
    constexpr uintptr_t slots = slabBytes / sizeof(MappingSlot);
    constexpr uintptr_t first = (sizeof(Slab) + sizeof(MappingSlot) - 1) / sizeof(MappingSlot);
    const uint64_t threshold = (uint64_t)(config.markPct * 10000.0 + 0.5);  // of 1000000
    uint64_t state = config.seed ? config.seed : 1;

    uintptr_t slabs = slabHighWater();
    for (uintptr_t i = 0; i < slabs; i++) {
      uintptr_t slab = slabBase + i * slabBytes;
      if (!isReservedSlab(slab)) continue;
      for (uintptr_t s = first; s < slots; s++) {
        uintptr_t address = slab + s * sizeof(MappingSlot);
        auto *word = reinterpret_cast<uint64_t *>(address);
        uint64_t value = __atomic_load_n(word, __ATOMIC_RELAXED);
        if (value == 0 || (value & YUKON_HTE_INVALID) != 0) continue;
        if ((value & ~(slabBytes - 1)) == slab) continue;  // free
        live++;
        if (nextRandom(state) % 1000000 >= threshold) continue;
        uint64_t marked = config.route == Route::Dry ? value : (value | YUKON_HTE_INVALID);
        if (!__atomic_compare_exchange_n(word, &value, marked, false, __ATOMIC_ACQ_REL,
                                         __ATOMIC_RELAXED)) {
          continue;
        }
        reinterpret_cast<alaska::Mapping *>(address)->invalidate();
        markedAtStart++;
      }
    }
  }


  static void *injectorMain(void *) {
    uint64_t state = config.seed ? config.seed : 1;
    struct timespec period = {
        (time_t)(config.periodUs / 1000000), (long)(config.periodUs % 1000000) * 1000};
    while (__atomic_load_n(&running, __ATOMIC_ACQUIRE)) {
      nanosleep(&period, nullptr);
      rounds++;
      for (uint64_t i = 0; i < config.batch; i++) {
        if (markOne(state)) {
          injected++;
        } else {
          misses++;
        }
      }
    }
    return nullptr;
  }


  // Called by the SIGSEGV handler. Returns true if the fault was an injected handle fault and
  // the mapping is valid again, so the access can run again.
  static bool fixFromSignal(siginfo_t *info) {
    if (config.route == Route::Off || info->si_code != SEGV_ACCERR) return false;
    // si_addr is stval: bits 63:62 are the access type, bits 61:32 the HID.
    uint64_t hid = ((uint64_t)info->si_addr >> 32) & ((1UL << 30) - 1);
    uintptr_t address = alaska::alloc::slabBase + hid * sizeof(alaska::alloc::MappingSlot);
    if (!alaska::alloc::isReservedSlab(address)) return false;
    auto *word = reinterpret_cast<uint64_t *>(address);
    if ((__atomic_fetch_and(word, ~YUKON_HTE_INVALID, __ATOMIC_ACQ_REL) & YUKON_HTE_INVALID) ==
        0) {
      return false;
    }
    reinterpret_cast<alaska::Mapping *>(address)->invalidate();
    signalFaults = signalFaults + 1;
    return true;
  }


  static void signalHandler(int sig, siginfo_t *info, void *) {
    if (fixFromSignal(info)) return;
    sigaction(sig, &previousAction, nullptr);
  }


  // Clear the bit in every mapping that is still marked, and invalidate it.
  static void clearMarked(void) {
    using namespace alaska::alloc;
    constexpr uintptr_t slots = slabBytes / sizeof(MappingSlot);
    uintptr_t slabs = slabHighWater();
    for (uintptr_t i = 0; i < slabs; i++) {
      uintptr_t slab = slabBase + i * slabBytes;
      if (!isReservedSlab(slab)) continue;
      for (uintptr_t s = 0; s < slots; s++) {
        uintptr_t address = slab + s * sizeof(MappingSlot);
        auto *word = reinterpret_cast<uint64_t *>(address);
        if ((__atomic_load_n(word, __ATOMIC_RELAXED) & YUKON_HTE_INVALID) == 0) continue;
        if (__atomic_fetch_and(word, ~YUKON_HTE_INVALID, __ATOMIC_ACQ_REL) & YUKON_HTE_INVALID) {
          reinterpret_cast<alaska::Mapping *>(address)->invalidate();
          cleared++;
        }
      }
    }
  }


  static void kbeDelegate(int on) {
    struct yukon_kbe_delegate delegate = {(uint32_t)on, 1UL << YUKON_CAUSE_HANDLE_FAULT};
    if (ioctl(kbeDevice, YUKON_KBE_DELEGATE, &delegate) != 0) {
      alaska::printf("YUKON_HFAULT: KBE delegation failed\n");
      exit(2);
    }
  }


  // Start the injector at the start of the region of interest.
  static void start(void) {
    if (!parse(config)) return;

    struct sigaction action = {};
    action.sa_sigaction = signalHandler;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &action, &previousAction);

    if (config.route == Route::Kbe) {
      kbeDevice = open("/dev/kernel-bypass", O_RDWR);
      if (kbeDevice < 0 ||
          ioctl(kbeDevice, YUKON_KBE_INSTALL_TARGET, (unsigned long)yukon_hfault_kbe_entry) != 0) {
        alaska::printf("YUKON_HFAULT: /dev/kernel-bypass is not usable\n");
        exit(2);
      }
      kbeDelegate(1);
    }

    if (config.markPct >= 0) markAtStart();
    active = true;
    if (!config.thread) return;
    __atomic_store_n(&running, 1, __ATOMIC_RELEASE);
    if (pthread_create(&injector, nullptr, injectorMain, nullptr) != 0) {
      alaska::printf("YUKON_HFAULT: cannot start the injector thread\n");
      exit(2);
    }
  }


  // Stop the injector at the end of the region of interest and print the counters.
  static void stop(void) {
    if (config.route == Route::Off || !active) return;
    active = false;
    if (config.thread) {
      __atomic_store_n(&running, 0, __ATOMIC_RELEASE);
      pthread_join(injector, nullptr);
    }
    if (config.route == Route::Kbe) {
      kbeDelegate(0);
    }
    clearMarked();

    static const char *const names[] = {"off", "kbe", "sig", "dry"};
    alaska::printf("YUKON_HFAULT_ROUTE=%s\n", names[(int)config.route]);
    alaska::printf("YUKON_HFAULT_PERIOD_US=%lu\n", config.periodUs);
    alaska::printf("YUKON_HFAULT_BATCH=%lu\n", config.batch);
    alaska::printf("YUKON_HFAULT_SEED=%lu\n", config.seed);
    alaska::printf("YUKON_HFAULT_MARK_PCT=%g\n", config.markPct);
    alaska::printf("YUKON_HFAULT_LIVE=%lu\n", live);
    alaska::printf("YUKON_HFAULT_MARKED_AT_START=%lu\n", markedAtStart);
    alaska::printf("YUKON_HFAULT_ROUNDS=%lu\n", rounds);
    alaska::printf("YUKON_HFAULT_INJECTED=%lu\n", injected);
    alaska::printf("YUKON_HFAULT_MISSES=%lu\n", misses);
    alaska::printf("YUKON_HFAULT_KBE_FAULTS=%lu\n", yukon_hfault_kbe_faults);
    alaska::printf("YUKON_HFAULT_SIG_FAULTS=%lu\n", signalFaults);
    alaska::printf("YUKON_HFAULT_CLEARED=%lu\n", cleared);
  }

}  // namespace yukon_hfault
