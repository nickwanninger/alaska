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

#include <alaska/alloc/FreeList.hpp>
#include <alaska/alloc/Region.hpp>
#include <stdint.h>

namespace alaska::vm {

  // A page that keeps objects in the order that the VM places them, for objects of all size
  // classes. The order is the grouping: neighbors in a page that belong to the same group leave
  // and come back together. The VM appends an object at the end and never reuses a hole. A page
  // gives its memory back when its last object leaves.
  //
  // Layout: the descriptor, then objects in address order. Each object has an 8-byte header in
  // front of it and starts on a 16-byte boundary, as in a SizedPage:
  //
  //   header bits 63:56  size class
  //          bits 55:48  group, modulo 256 (only neighbors compare groups)
  //          bits 47:0   the handle table entry (the reverse mapping)
  //
  // `live` has one bit per 16-byte unit, set where a live object starts. A walk over the
  // neighbors of an object reads this map, so it skips holes without touching them.
  //
  // The caller holds the VM lock for every method that changes a page.
  struct CohortPage {
    static constexpr uintptr_t unit = 16;
    static constexpr uint32_t units = alloc::pageBytes / unit;

    uint64_t live[units / 64];
    // The list of all cohort pages.
    CohortPage *next;
    CohortPage *previous;
    uint32_t cursor;     // the offset of the next header
    uint32_t liveBytes;  // the slot bytes of the live objects
    uint8_t group;       // the group of the last object
    bool staging;        // holds prefetched objects that the program did not use yet

    static CohortPage *of(const void *data) {
      return alloc::regionOf<CohortPage, alloc::pageBytes>(data);
    }

    // The bytes that an object of `cls` takes: the object, its header, and alignment padding.
    static uint32_t strideOf(size_t cls) { return uint32_t(cls + 2) * 16; }


    // Set up a zeroed page.
    void init(bool isStaging) {
      cursor = uint32_t((sizeof(CohortPage) + sizeof(uint64_t) + unit - 1) & ~(unit - 1)) -
               uint32_t(sizeof(uint64_t));
      staging = isStaging;
    }


    // Append an object of `cls` for the entry `mapping`. With `newGroup`, it starts a group;
    // otherwise it joins the group of the last object. Returns null if the page is full.
    void *append(alloc::MappingSlot *mapping, size_t cls, bool newGroup) {
      uint32_t stride = strideOf(cls);
      if (cursor + stride > alloc::pageBytes) {
        return nullptr;
      }
      if (newGroup) {
        group++;
      }

      uintptr_t header = reinterpret_cast<uintptr_t>(this) + cursor;
      *reinterpret_cast<uint64_t *>(header) =
          uint64_t(cls) << 56 | uint64_t(group) << 48 | reinterpret_cast<uintptr_t>(mapping);
      cursor += stride;
      liveBytes += stride;

      void *data = reinterpret_cast<void *>(header + sizeof(uint64_t));
      uint32_t index = indexOf(data);
      live[index / 64] |= 1UL << (index % 64);
      return data;
    }


    // Remove the object at `data`. Returns true if the page has no live object left.
    bool remove(void *data) {
      uint32_t index = indexOf(data);
      live[index / 64] &= ~(1UL << (index % 64));
      liveBytes -= strideOf(classOf(data));
      return liveBytes == 0;
    }


    static size_t classOf(const void *data) { return headerOf(data) >> 56; }

    static uint8_t groupOf(const void *data) { return uint8_t(headerOf(data) >> 48); }

    static uint64_t *entryOf(const void *data) {
      return reinterpret_cast<uint64_t *>(headerOf(data) & ((1UL << 48) - 1));
    }


    // The first live object of the page, or null.
    void *first() { return firstFrom(0); }


    // The live object after the one at `data`, or null.
    void *after(const void *data) { return firstFrom(indexOf(data) + 1); }


    // The live object before the one at `data`, or null.
    void *before(const void *data) {
      uint32_t index = indexOf(data);
      uint32_t word = index / 64;
      uint64_t bits = live[word] & ((1UL << (index % 64)) - 1);
      while (bits == 0) {
        if (word == 0) {
          return nullptr;
        }
        bits = live[--word];
      }
      return at(word * 64 + 63 - __builtin_clzl(bits));
    }


   private:
    static uint64_t headerOf(const void *data) { return static_cast<const uint64_t *>(data)[-1]; }

    static uint32_t indexOf(const void *data) {
      return uint32_t((reinterpret_cast<uintptr_t>(data) % alloc::pageBytes) / unit);
    }

    void *at(uint32_t index) {
      return reinterpret_cast<void *>(reinterpret_cast<uintptr_t>(this) + index * unit);
    }

    void *firstFrom(uint32_t index) {
      if (index >= units) {
        return nullptr;
      }
      uint32_t word = index / 64;
      uint64_t bits = live[word] & (~0UL << (index % 64));
      while (bits == 0) {
        if (++word == units / 64) {
          return nullptr;
        }
        bits = live[word];
      }
      return at(word * 64 + __builtin_ctzl(bits));
    }
  };

  // The header has 48 bits for the entry address and 8 for the size class.
  static_assert(alloc::slabLimit <= 1UL << 48);

}  // namespace alaska::vm
