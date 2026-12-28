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
#include <alaska/util/utils.h>
#include <stdint.h>

// Aligned regions back every allocator policy. A policy keeps its descriptor at the base of
// each region, so `regionOf` recovers the descriptor from any address inside the region.
namespace alaska::alloc {

  // A handle slab holds mapping entries. Its address range fixes the handle IDs it can encode.
  inline constexpr uintptr_t slabBytes = 2UL << 20;

  // An object page holds the slots of one policy.
  inline constexpr uintptr_t pageBytes = 64UL << 10;

  // The virtual size of the range that object pages come from. Demand paging commits memory.
  inline constexpr uintptr_t pageRangeBytes = 32UL << 30;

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


  // Map `bytes` of address space aligned to `alignment`, without committing memory. Returns 0
  // when the system has no address space left.
  uintptr_t reserveRange(uintptr_t bytes, uintptr_t alignment);

  // Reserve one zeroed slab in the encodable range. The first call maps the whole range: from
  // the Yukon kernel module's /dev/alaska when it exists, otherwise anonymous memory. Returns
  // null when the range is full or another mapping uses part of it.
  void *reserveSlab();

  // Give a slab's memory back to the system. The range stays mapped. No mapping in the slab may
  // be live.
  void releaseSlab(void *slab);

  // True if `address` is inside a slab that reserveSlab returned and releaseSlab did not free.
  bool isReservedSlab(uintptr_t address);

  // One past the highest slab index that reserveSlab returned. Slab i starts at
  // slabBase + i * slabBytes.
  uintptr_t slabHighWater();

  // The descriptor of /dev/alaska when it backs the slab range, or -1.
  int handleTableDescriptor();

  // Reserve one zeroed object page, aligned to pageBytes, from the page range. Returns null
  // when the range is full.
  void *reservePage();

  // Give an object page's memory back to the system and keep the page for reuse. No slot in
  // it may be live.
  void releasePage(void *page);

  // The number of object pages in use: reserved and not released.
  uintptr_t pagesInUse();

  // The start of the page range, or 0 before the first page reservation. Only reservePage
  // writes it, once.
  inline uintptr_t pageRangeBase = 0;

  // True if `address` is inside the page range, whether or not its page is in use.
  ALASKA_INLINE inline bool isPageAddress(uintptr_t address) {
    uintptr_t base = __atomic_load_n(&pageRangeBase, __ATOMIC_RELAXED);
    return address - base < pageRangeBytes && base != 0;
  }

  // A new owner token: nonzero and never returned before. A cache's per-thread state takes one
  // when it first reserves a region and stores it in each region it reserves. The token moves
  // with the state, so it names the state, not a thread or an address.
  uint64_t newOwnerToken();

}  // namespace alaska::alloc
