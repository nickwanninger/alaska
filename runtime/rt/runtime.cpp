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

// Entry points of the compiler runtime that are not allocation or barriers.

#include <alaska.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>


extern "C" uint64_t alaska_timestamp() {
  struct timespec spec;
  clock_gettime(CLOCK_MONOTONIC, &spec);
  return spec.tv_sec * (1000 * 1000 * 1000) + spec.tv_nsec;
}


// Software translation (rt/translate.cpp) calls this when a mapping has a fault bit set. This
// runtime never sets one, so a call means a corrupt mapping or a stray handle.
extern "C" __attribute__((preserve_all)) void *alaska_handle_fault(uint64_t handle) asm(
    "alaska.HF");

extern "C" __attribute__((preserve_all)) void *alaska_handle_fault(uint64_t handle) {
  fprintf(stderr, "alaska: handle fault on %p, but this runtime sets no fault bits\n",
          (void *)handle);
  abort();
}
