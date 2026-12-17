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

#include <alaska/config.h>
#include <stdint.h>

// Aligned regions back every allocator policy. A policy keeps its descriptor at the base of
// each region, so `regionOf` recovers the descriptor from any address inside the region.
namespace alaska::alloc {

  // A handle slab holds mapping entries. Its address range fixes the handle IDs it can encode.
  inline constexpr uintptr_t slabBytes = 2UL << 20;

  // An object page holds the slots of one policy.
  inline constexpr uintptr_t pageBytes = 64UL << 10;

  // Mappings in [slabBase, slabLimit) encode to handles with top bits 10. See
  // alaska::Mapping::to_handle and alaska::Mapping::is_handle_slow.
  inline constexpr uintptr_t slabBase =
      0x8000000000000000UL >> (ALASKA_SIZE_BITS - ALASKA_SQUEEZE_BITS);
  inline constexpr uintptr_t slabLimit = slabBase + slabBase / 2;


  // Return the descriptor of the aligned region that contains `address`.
  template <class Region, uintptr_t bytes>
  Region *regionOf(const void *address) {
    return reinterpret_cast<Region *>(reinterpret_cast<uintptr_t>(address) & ~(bytes - 1));
  }


  // Reserve one zeroed slab in the encodable range. The first call maps the whole range without
  // committing memory. Returns null when the range is full or another mapping uses part of it.
  void *reserveSlab();

  // Give a slab's memory back to the system. The range stays mapped. No mapping in the slab may
  // be live.
  void releaseSlab(void *slab);

  // True if `address` is inside a slab that reserveSlab returned and releaseSlab did not free.
  bool isReservedSlab(uintptr_t address);

  // Reserve one zeroed object page, aligned to pageBytes. Returns null when the system is out
  // of memory.
  void *reservePage();

  // Give an object page back to the system. No slot in it may be live.
  void releasePage(void *page);

  // A new owner token: nonzero and never returned before. A cache's per-thread state takes one
  // when it first reserves a region and stores it in each region it reserves. The token moves
  // with the state, so it names the state, not a thread or an address.
  uint64_t newOwnerToken();

}  // namespace alaska::alloc
