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

// The parts of yukon and yukon_stub that do not depend on the allocation mode: the libc entry
// points, the region-of-interest markers, and the fault handler. Include this file once, after
// defining `YukonAllocator`. With YUKON_HFAULT defined, include hfault.h first: the region of
// interest then runs the handle fault injector, and the fault handler fixes injected faults.

#pragma once

#include <alaska/util/Logger.hpp>
#include <rt/Allocator.hpp>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <ucontext.h>
#include <unistd.h>

#include "./aligned.h"

#define PUBLIC __attribute__((visibility("default")))



//=========================
// Cycle counters
//=========================

#if defined(__riscv)
static inline uint64_t read_instret() {
  uint64_t instret;
  asm volatile("rdinstret %0" : "=r"(instret));
  return instret;
}

static inline uint64_t read_cycles() {
  uint64_t cycles;
  asm volatile("rdcycle %0" : "=r"(cycles));
  return cycles;
}
#elif defined(__x86_64__)
static inline uint64_t read_instret() { return 0; }

static inline uint64_t read_cycles() { return __builtin_ia32_rdtsc(); }
#else
#error "yukon/shared.h supports RISC-V and x86-64"
#endif



//=========================
// Region of interest
//=========================

static int in_roi = 0;
static uint64_t roi_start_insts = 0;
static uint64_t roi_start_cycles = 0;


// Benchmarks find this with dlsym and call it at the start and end of their measured region.
extern "C" PUBLIC void yukon_change_roi(int roi_enabled) {
  if (roi_enabled) {
#ifdef YUKON_HFAULT
    // The setup (device, ioctls, thread) prints to the console: keep it out of the region.
    yukon_hfault::start();
#endif
    roi_start_insts = read_instret();
    roi_start_cycles = read_cycles();
    alaska::printf("YUKON_START_CRITICAL=%zu\n", roi_start_cycles);
    in_roi = 1;
    return;
  }

  if (!in_roi) {
    return;
  }
  uint64_t end_insts = read_instret();
  uint64_t end_cycles = read_cycles();
#ifdef YUKON_HFAULT
  yukon_hfault::stop();
#endif
  alaska::printf("YUKON_END_CRITICAL=%zu\n", end_cycles);
  alaska::printf("YUKON_ROI_CYCLES=%zu\n", end_cycles - roi_start_cycles);
  alaska::printf("YUKON_ROI_INSTRET=%zu\n", end_insts - roi_start_insts);
  in_roi = 0;
}


// Localization is not part of this runtime. These stay so that callers still link.
extern "C" PUBLIC void yukon_enable_localization(int) {}

extern "C" PUBLIC void yukon_enable_printing(int) {}



//=========================
// Fault handler
//=========================

// Print the faulting address, the program counter and the address map, then exit.
static void yukon_fault_handler(int sig, siginfo_t *info, void *context) {
#ifdef YUKON_HFAULT
  // An injected handle fault: the mapping is valid again, so return to the access.
  if (sig == SIGSEGV && yukon_hfault::fixFromSignal(info)) return;
#endif
  alaska::printf("YUKON: fault %d at address: %p\n", sig, info->si_addr);
#if defined(__riscv)
  auto *uc = static_cast<ucontext_t *>(context);
  alaska::printf("YUKON: Instruction pointer: %p\n", (void *)uc->uc_mcontext.__gregs[REG_PC]);
#else
  (void)context;
#endif

  char command[64];
  snprintf(command, sizeof(command), "cat /proc/%d/maps", getpid());
  // The shell must not load this library again.
  setenv("LD_PRELOAD", "", 1);
  system(command);
  exit(-1);
}


static void __attribute__((constructor)) yukon_install_fault_handler(void) {
  struct sigaction action = {};
  action.sa_sigaction = yukon_fault_handler;
  sigemptyset(&action.sa_mask);
  action.sa_flags = SA_SIGINFO;
  sigaction(SIGSEGV, &action, nullptr);
  sigaction(SIGILL, &action, nullptr);
}



//=========================
// libc entry points
//=========================

static void *yukon_aligned(size_t alignment, size_t size) {
  return YukonAllocator::hallocAligned(alignment, size);
}


PUBLIC void *operator new(size_t size) { return malloc(size); }
PUBLIC void *operator new[](size_t size) { return malloc(size); }
PUBLIC void operator delete(void *pointer) noexcept { free(pointer); }
PUBLIC void operator delete(void *pointer, size_t) noexcept { free(pointer); }
PUBLIC void operator delete[](void *pointer) noexcept { free(pointer); }


extern "C" {
PUBLIC void *malloc(size_t size) { return YukonAllocator::halloc(size); }
PUBLIC void *calloc(size_t count, size_t size) { return YukonAllocator::hcalloc(count, size); }
PUBLIC void *realloc(void *pointer, size_t size) { return YukonAllocator::hrealloc(pointer, size); }
PUBLIC void free(void *pointer) { YukonAllocator::hfree(pointer); }
PUBLIC size_t malloc_usable_size(void *pointer) { return YukonAllocator::usableSize(pointer); }

PUBLIC int posix_memalign(void **memptr, size_t alignment, size_t size) {
  return shared_posix_memalign(yukon_aligned, memptr, alignment, size);
}

PUBLIC void *aligned_alloc(size_t alignment, size_t size) {
  return shared_aligned_alloc(yukon_aligned, alignment, size);
}

PUBLIC void *memalign(size_t alignment, size_t size) {
  return shared_memalign(yukon_aligned, alignment, size);
}

PUBLIC void *valloc(size_t size) { return shared_valloc(yukon_aligned, size); }
}
