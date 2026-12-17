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
#include <stddef.h>

namespace alaska::alloc {

  // An object page of one size class. Each slot is an 8-byte Slot header followed by the
  // object. The descriptor occupies the first `firstSlot` bytes, so every object is 16-byte
  // aligned.
  struct SizedPage : FreeList<Slot> {
    static constexpr uintptr_t firstSlot = 56;

    SizedPage *nextOwned;
    uint32_t sizeClass;

    static SizedPage *of(const void *data) { return regionOf<SizedPage, pageBytes>(data); }

    // The slot stride: the class size, the header, and padding to keep 16-byte alignment.
    static uintptr_t stride(size_t cls) { return (cls + 2) * 16; }

    bool supply() { return FreeList::supply(uintptr_t(this) + pageBytes, stride(sizeClass)); }
  };

  static_assert(sizeof(SizedPage) <= SizedPage::firstSlot);
  static_assert((SizedPage::firstSlot + sizeof(Slot)) % 16 == 0);


  // An object policy with size classes in 16-byte steps, in the style of mimalloc. Each thread
  // cache owns a list of pages per class and allocates from one active page per class. A free
  // into the active page of its class is local on the fast path. A free into any other page of
  // the same cache is local on the slow path. A free into a page of another cache goes to that
  // page's remote list, which the owner drains when it refills from the page.
  struct SizedPageHeap {
    static constexpr uint32_t classes = 256;

    // Objects of `maxSize` bytes or more do not fit in a class.
    static constexpr size_t maxSize = classes * 16;

    static bool fits(size_t size) { return size != 0 && size < maxSize; }

    // Call only with a size that fits.
    static size_t sizeClass(size_t size) { return (size - 1) / 16; }

    static size_t classSize(size_t cls) { return (cls + 1) * 16; }

    // The usable size of the object at `data`.
    static size_t usableSize(const void *data) { return classSize(SizedPage::of(data)->sizeClass); }


    // The per-thread state. Only the owning thread calls these methods.
    struct Local {
      SizedPage *active[classes]{};
      SizedPage *owned[classes]{};
      // Zero until the first page reservation.
      uint64_t owner{};

      // Take a slot from the active page of `cls` and record `mapping` in its header. Returns
      // the object address, or null if the active page is empty.
      ALASKA_INLINE void *tryAllocate(size_t cls, MappingSlot *mapping) {
        auto *page = active[cls];
        if (!page) {
          return nullptr;
        }
        return claim(page->take(), mapping);
      }

      // Make a page of `cls` with free slots active and allocate from it. Returns null if no
      // page can be reserved.
      [[gnu::noinline]] void *refill(size_t cls, MappingSlot *mapping) {
        auto *page = active[cls];
        if (page && page->supply()) {
          return claim(page->take(), mapping);
        }

        for (page = owned[cls]; page; page = page->nextOwned) {
          if (page != active[cls] && page->supply()) {
            active[cls] = page;
            return claim(page->take(), mapping);
          }
        }

        void *memory = reservePage();
        if (!memory) {
          return nullptr;
        }
        if (!owner) {
          owner = newOwnerToken();
        }
        page = static_cast<SizedPage *>(memory);
        page->owner = owner;
        page->sizeClass = cls;
        page->cursor = uintptr_t(page) + SizedPage::firstSlot;
        page->nextOwned = owned[cls];
        owned[cls] = active[cls] = page;
        page->supply();
        return claim(page->take(), mapping);
      }

      // Free the object at `data` if its page is the active page of its class. Returns false
      // otherwise, and the caller must call releaseSlow.
      ALASKA_INLINE bool tryRelease(void *data) {
        auto *page = SizedPage::of(data);
        if (active[page->sizeClass] != page) {
          return false;
        }
        page->put(static_cast<Slot *>(data) - 1);
        return true;
      }

      // Free the object at `data` into a page that is not active.
      [[gnu::noinline]] void releaseSlow(void *data) {
        auto *page = SizedPage::of(data);
        auto *slot = static_cast<Slot *>(data) - 1;

        // Only the owner touches `available`, so a free into its own page needs no atomic.
        if (page->ownedBy(owner)) {
          page->put(slot);
          return;
        }
        page->pushRemote(slot);
      }

      // Unmap every owned page. Call only after every object in them is free and no other
      // thread can still return one.
      void releaseStorage() {
        for (uint32_t cls = 0; cls < classes; cls++) {
          while (auto *page = owned[cls]) {
            owned[cls] = page->nextOwned;
            releasePage(page);
          }
          active[cls] = nullptr;
        }
      }

     private:
      ALASKA_INLINE static void *claim(Slot *slot, MappingSlot *mapping) {
        if (!slot) {
          return nullptr;
        }
        slot->owner = mapping;
        return slot + 1;
      }
    };
  };

}  // namespace alaska::alloc
