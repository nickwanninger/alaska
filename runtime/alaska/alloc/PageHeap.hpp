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

  // An object policy with size classes in 16-byte steps, in the style of mimalloc. Each thread
  // cache owns a list of pages per class and allocates from one active page per class. A free
  // into the active page of its class is local on the fast path. A free into any other page of
  // the same cache is local on the slow path. A free into a page of another cache goes to that
  // page's remote list, which the owner drains when it refills from the page.
  //
  // `Page` sets the layout of slots and reverse mappings inside a page. It must provide:
  //   headerBytes, the part of each slot that is not the object
  //   uint32_t sizeClass; Page *nextOwned; bool ownedBy(uint64_t token) const;
  //   static Page *of(const void *data); Slot *headerOf(void *data);
  //   void init(size_t cls, uint64_t owner);   (on a zeroed page)
  //   bool supply();
  //   void *allocate(size_t cls, MappingSlot *mapping);   (null if the page has no free slot)
  //   void release(void *data);         (owner only)
  //   void releaseRemote(void *data);   (any thread)
  template <class Page>
  struct PageHeap {
    using PageType = Page;

    // The slots of a class take (cls + 1) * 16 bytes, with the header of the layout. So each slot
    // starts 16 bytes after the last multiple of 16, every object is 16-byte aligned, and no slot
    // has padding.
    static constexpr uint32_t classes = 256;

    // Objects of `maxSize` bytes or more do not fit in a class.
    static constexpr size_t maxSize = classes * 16 - Page::headerBytes;

    static bool fits(size_t size) { return size != 0 && size < maxSize; }

    // Call only with a size that fits.
    static size_t sizeClass(size_t size) { return (size + Page::headerBytes - 1) / 16; }

    static size_t classSize(size_t cls) { return (cls + 1) * 16 - Page::headerBytes; }

    // The usable size of the object at `data`.
    static size_t usableSize(const void *data) { return classSize(Page::of(data)->sizeClass); }

    // The mapping of the live object at `data`: the reverse mapping in its header.
    static MappingSlot *mappingOf(void *data) { return Page::of(data)->headerOf(data)->owner; }


    // The per-thread state. Only the owning thread calls these methods.
    struct Local {
      Page *active[classes]{};
      Page *owned[classes]{};
      // Zero until the first page reservation.
      uint64_t owner{};

      // Take a slot from the active page of `cls` and record `mapping` as its reverse mapping.
      // Returns the object address, or null if the active page is empty.
      ALASKA_INLINE void *tryAllocate(size_t cls, MappingSlot *mapping) {
        auto *page = active[cls];
        if (!page) {
          return nullptr;
        }
        return page->allocate(cls, mapping);
      }

      // Make a page of `cls` with free slots active and allocate from it. Returns null if no
      // page can be reserved.
      [[gnu::noinline]] void *refill(size_t cls, MappingSlot *mapping) {
        auto *page = active[cls];
        if (page && page->supply()) {
          return page->allocate(cls, mapping);
        }

        for (page = owned[cls]; page; page = page->nextOwned) {
          if (page != active[cls] && page->supply()) {
            active[cls] = page;
            return page->allocate(cls, mapping);
          }
        }

        void *memory = reservePage();
        if (!memory) {
          return nullptr;
        }
        if (!owner) {
          owner = newOwnerToken();
        }
        page = static_cast<Page *>(memory);
        page->init(cls, owner);
        page->nextOwned = owned[cls];
        owned[cls] = active[cls] = page;
        page->supply();
        return page->allocate(cls, mapping);
      }

      // Free the object at `data` if its page is the active page of its class. Returns false
      // otherwise, and the caller must call releaseSlow.
      ALASKA_INLINE bool tryRelease(void *data) {
        auto *page = Page::of(data);
        if (active[page->sizeClass] != page) {
          return false;
        }
        page->release(data);
        return true;
      }

      // Free the object at `data` into a page that is not active.
      [[gnu::noinline]] void releaseSlow(void *data) {
        auto *page = Page::of(data);

        // Only the owner touches a page's local list, so a free into its own page needs no
        // atomic.
        if (page->ownedBy(owner)) {
          page->release(data);
          return;
        }
        page->releaseRemote(data);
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
    };
  };

}  // namespace alaska::alloc
