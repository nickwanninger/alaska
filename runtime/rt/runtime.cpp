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
#include <alaska/alaska.hpp>
#include <alaska/vm/Vm.hpp>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>


extern "C" uint64_t alaska_timestamp() {
  struct timespec spec;
  clock_gettime(CLOCK_MONOTONIC, &spec);
  return spec.tv_sec * (1000 * 1000 * 1000) + spec.tv_nsec;
}


// Software translation (rt/translate.cpp) calls this when a mapping has a fault bit set.
extern "C" __attribute__((preserve_all)) void *alaska_handle_fault(uint64_t handle) asm(
    "alaska.HF");

#if ALASKA_VM

// With the Svalbard VM, a fault bit means a cold or out object (see alaska/vm/Vm.hpp). The
// handler fixes the mapping, and the access gets the new translation.
extern "C" __attribute__((preserve_all)) void *alaska_handle_fault(uint64_t handle) {
  auto *mapping = alaska::Mapping::from_handle((void *)handle);
  if (!alaska::vm::handleFault(mapping->handle_id())) {
    fprintf(stderr, "alaska: handle fault on %p is not a VM fault\n", (void *)handle);
    abort();
  }
  return (char *)mapping->get_pointer() + alaska::Mapping::offset_from_handle((void *)handle);
}


static void __attribute__((constructor)) alaska_vm_init(void) { alaska::vm::init("ALASKA_VM"); }


static void __attribute__((destructor)) alaska_vm_report(void) {
  if (alaska::vm::active) {
    alaska::vm::printStats("ALASKA_VM", false);
  }
}

#else

// This runtime never sets a fault bit, so a call means a corrupt mapping or a stray handle.
extern "C" __attribute__((preserve_all)) void *alaska_handle_fault(uint64_t handle) {
  fprintf(stderr, "alaska: handle fault on %p, but this runtime sets no fault bits\n",
          (void *)handle);
  abort();
}

#endif
