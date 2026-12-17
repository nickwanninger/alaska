/*
 * This file is part of the Alaska Handle-Based Memory Management System
 *
 * Copyright (c) 2024, Nick Wanninger <ncw@u.northwestern.edu>
 * Copyright (c) 2024, The Constellation Project
 * All rights reserved.
 *
 * This is free software.  You are permitted to use, redistribute,
 * and modify it as specified in the file "LICENSE".
 */

#include <alaska.h>
#include <rt/Allocator.hpp>



//=========================
// Allocation entry points
//=========================

// The compiler replaces calls to malloc, calloc, realloc, free and malloc_usable_size with
// these functions.

void *alaska_halloc(size_t sz) noexcept { return alaska::RuntimeAllocator::halloc(sz); }


void *alaska_hcalloc(size_t nmemb, size_t size) {
  return alaska::RuntimeAllocator::hcalloc(nmemb, size);
}


void *alaska_hrealloc(void *handle, size_t new_size) {
  return alaska::RuntimeAllocator::hrealloc(handle, new_size);
}


void alaska_hfree(void *ptr) { alaska::RuntimeAllocator::hfree(ptr); }


size_t alaska_usable_size(void *ptr) { return alaska::RuntimeAllocator::usableSize(ptr); }



//=========================
// Translation profiling
//=========================

#include <ck/map.h>

struct HitMiss {
  const char *key;
  uint64_t hit;
  uint64_t miss;
  uint64_t originalNull;
};

static ck::map<const char *, HitMiss> hitmiss;


// The compiler calls this at each translation site when it builds a translation profile.
extern "C" void __alaska_track_hitmiss(const char *key, uint64_t original, uint64_t result) {
  auto &hm = hitmiss[key];
  if (original == 0) hm.originalNull++;
  hm.key = key;

  if (original != result) {
    hm.hit++;
  } else {
    hm.miss++;
  }
}
