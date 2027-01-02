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

  // A page layout with the reverse mapping in front of each object. Each slot is an 8-byte Slot
  // header followed by the object. The free list links through the headers. The descriptor
  // occupies the first `firstSlot` bytes, and the stride keeps every object 16-byte aligned.
  struct SizedPage : FreeList<Slot> {
    static constexpr size_t headerBytes = sizeof(Slot);
    static constexpr uintptr_t firstSlot = 56;

    SizedPage *nextOwned;
    uint32_t sizeClass;

    static SizedPage *of(const void *data) { return regionOf<SizedPage, pageBytes>(data); }

    // The slot stride: the header and the object.
    static uintptr_t stride(size_t cls) { return (cls + 1) * 16; }

    // The header of the object at `data`.
    static Slot *headerOf(void *data) { return static_cast<Slot *>(data) - 1; }

    void init(size_t cls, uint64_t token) {
      owner = token;
      sizeClass = cls;
      cursor = uintptr_t(this) + firstSlot;
    }

    bool supply() { return FreeList::supply(uintptr_t(this) + pageBytes, stride(sizeClass)); }

    ALASKA_INLINE void *allocate(size_t, MappingSlot *mapping) {
      Slot *slot = take();
      if (!slot) {
        return nullptr;
      }
      slot->owner = mapping;
      return slot + 1;
    }

    ALASKA_INLINE void release(void *data) { put(headerOf(data)); }

    void releaseRemote(void *data) { pushRemote(headerOf(data)); }
  };

  static_assert(sizeof(SizedPage) <= SizedPage::firstSlot);
  static_assert((SizedPage::firstSlot + sizeof(Slot)) % 16 == 0);


  using SizedPageHeap = PageHeap<SizedPage>;

}  // namespace alaska::alloc
