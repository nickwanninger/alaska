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

#include <alaska/alloc/PageHeap.hpp>

namespace alaska::alloc {

  // A page layout with all reverse mappings in one array at the start of the page:
  //
  //   [descriptor][header 0 .. header N-1][pad to 16][object 0 .. object N-1]
  //
  // Header i belongs to object i. The free list links through the headers, so allocation and
  // free touch the descriptor and the header array, not the object. Objects are packed at the
  // class size with no per-object padding, and every object is 16-byte aligned.
  struct PackedPage : FreeList<Slot> {
    // The headers are in their own array.
    static constexpr size_t headerBytes = 0;
    static constexpr uintptr_t firstHeader = 72;

    PackedPage *nextOwned;
    uint32_t sizeClass;
    // ceil(2^35 / class size). For an offset that is a multiple of the class size and smaller
    // than pageBytes, (offset * headerDivisor) >> 32 is exactly 8 times the quotient: the
    // offset of the object's header in the header array.
    uint32_t headerDivisor;
    uintptr_t objects;
    uintptr_t headerEnd;
    // Object i is at header(i) * (class size / 8) + objectBias, in modulo 2^64 arithmetic.
    uintptr_t objectBias;

    static PackedPage *of(const void *data) { return regionOf<PackedPage, pageBytes>(data); }

    uintptr_t headers() const { return uintptr_t(this) + firstHeader; }

    // The header of the object at `data`.
    Slot *headerOf(void *data) const {
      uintptr_t offset = ((uintptr_t(data) - objects) * headerDivisor) >> 32;
      return reinterpret_cast<Slot *>(headers() + offset);
    }

    // Size the header array: the largest count whose headers and objects fit in the page.
    void init(size_t cls, uint64_t token) {
      uintptr_t size = (cls + 1) * 16;
      uintptr_t count = (pageBytes - firstHeader) / (size + sizeof(Slot));
      while (((firstHeader + count * sizeof(Slot) + 15) & ~15UL) + count * size > pageBytes) {
        count--;
      }

      owner = token;
      sizeClass = cls;
      headerDivisor = ((1UL << 35) + size - 1) / size;
      headerEnd = headers() + count * sizeof(Slot);
      objects = (headerEnd + 15) & ~15UL;
      objectBias = objects - headers() * (size / sizeof(Slot));
      cursor = headers();
    }

    bool supply() { return FreeList::supply(headerEnd, sizeof(Slot)); }

    ALASKA_INLINE void *allocate(size_t cls, MappingSlot *mapping) {
      Slot *slot = take();
      if (!slot) {
        return nullptr;
      }
      slot->owner = mapping;
      uintptr_t data = uintptr_t(slot) * ((cls + 1) * 16 / sizeof(Slot)) + objectBias;
      // A slot always maps to an object, so the caller needs no null check.
      if (!data) {
        __builtin_unreachable();
      }
      return reinterpret_cast<void *>(data);
    }

    ALASKA_INLINE void release(void *data) { put(headerOf(data)); }

    void releaseRemote(void *data) { pushRemote(headerOf(data)); }
  };

  static_assert(sizeof(PackedPage) <= PackedPage::firstHeader);


  using PackedPageHeap = PageHeap<PackedPage>;

}  // namespace alaska::alloc
