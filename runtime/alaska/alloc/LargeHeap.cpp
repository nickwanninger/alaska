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

#include <alaska/alloc/LargeHeap.hpp>
#include <alaska/alloc/Region.hpp>

#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <sys/mman.h>

namespace alaska::alloc::runs {

  static constexpr uintptr_t pageSize = 4096;
  static constexpr uintptr_t rangeBytes = 32UL << 30;

  // Free runs of up to this many pages wait in a list per page count. Longer runs wait in one
  // list. A request takes the shortest binned run that is long enough, then the first long run
  // that is, and returns the rest of the run to the lists.
  static constexpr uintptr_t binnedPages = 64;


  // In front of each object, in the first page of its run.
  struct Header {
    uintptr_t run;
    uintptr_t pages;
  };

  static_assert(sizeof(Header) == 16);


  // A free run, stored in its first page. The other pages of a free run hold no memory.
  struct FreeRun {
    FreeRun *next;
    uintptr_t pages;
  };


  static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

  // The range. rangeBase is written once, under the lock, before any run exists.
  static uintptr_t rangeBase = 0;
  static uintptr_t rangeNext = 0;

  static FreeRun *bins[binnedPages + 1];
  static FreeRun *longRuns = nullptr;



  //=========================
  // Run lists
  //=========================

  static void pushFree(uintptr_t run, uintptr_t pages) {
    auto *node = reinterpret_cast<FreeRun *>(run);
    node->pages = pages;
    FreeRun **list = pages <= binnedPages ? &bins[pages] : &longRuns;
    node->next = *list;
    *list = node;
  }


  // Take a free run of exactly `pages` pages, splitting a longer run when needed. Call with
  // the lock held. Returns 0 if no free run is long enough.
  static uintptr_t takeFree(uintptr_t pages) {
    // The shortest binned run that is long enough, then the first long run that is.
    FreeRun **link = nullptr;
    for (uintptr_t length = pages; length <= binnedPages && !link; length++) {
      if (bins[length]) {
        link = &bins[length];
      }
    }
    if (!link) {
      for (link = &longRuns; *link && (*link)->pages < pages; link = &(*link)->next) {
      }
    }
    if (!*link) {
      return 0;
    }

    FreeRun *node = *link;
    *link = node->next;
    if (node->pages > pages) {
      pushFree(uintptr_t(node) + pages * pageSize, node->pages - pages);
    }
    return uintptr_t(node);
  }


  // A run of `pages` pages. Only its first page can hold old bytes. Returns 0 when the range
  // is full.
  static uintptr_t takeRun(uintptr_t pages) {
    pthread_mutex_lock(&lock);

    if (rangeBase == 0) {
      rangeBase = reserveRange(rangeBytes, pageSize);
      rangeNext = rangeBase;
    }

    uintptr_t run = takeFree(pages);
    if (run == 0 && rangeBase != 0 && rangeNext + pages * pageSize <= rangeBase + rangeBytes) {
      run = rangeNext;
      rangeNext += pages * pageSize;
    }

    pthread_mutex_unlock(&lock);
    return run;
  }



  //=========================
  // Objects
  //=========================

  void *allocate(size_t alignment, size_t size) {
    if (alignment < sizeof(Header)) {
      alignment = sizeof(Header);
    }
    if (size > rangeBytes || alignment > rangeBytes) {
      errno = ENOMEM;
      return nullptr;
    }

    // Runs start on a page, so the object starts at most `alignment` bytes into its run.
    uintptr_t pages = (alignment + size + pageSize - 1) / pageSize;
    uintptr_t run = takeRun(pages);
    if (run == 0) {
      errno = ENOMEM;
      return nullptr;
    }

    uintptr_t data = (run + sizeof(Header) + alignment - 1) & ~(alignment - 1);
    auto *header = reinterpret_cast<Header *>(data) - 1;
    header->run = run;
    header->pages = pages;
    return reinterpret_cast<void *>(data);
  }


  void *allocateZeroed(size_t size) {
    void *data = allocate(sizeof(Header), size);
    if (!data) {
      return nullptr;
    }

    // Only the first page of a run can hold old bytes.
    auto *header = static_cast<Header *>(data) - 1;
    uintptr_t firstPageEnd = header->run + pageSize;
    uintptr_t dirty = firstPageEnd - uintptr_t(data);
    memset(data, 0, size < dirty ? size : dirty);
    return data;
  }


  void release(void *data) {
    auto *header = static_cast<Header *>(data) - 1;
    uintptr_t run = header->run;
    uintptr_t pages = header->pages;

    if (pages > 1) {
      madvise(reinterpret_cast<void *>(run + pageSize), (pages - 1) * pageSize, MADV_DONTNEED);
    }

    pthread_mutex_lock(&lock);
    pushFree(run, pages);
    pthread_mutex_unlock(&lock);
  }


  size_t usableSize(void *data) {
    auto *header = static_cast<Header *>(data) - 1;
    return header->run + header->pages * pageSize - uintptr_t(data);
  }


  bool owns(const void *pointer) {
    uintptr_t base = __atomic_load_n(&rangeBase, __ATOMIC_RELAXED);
    return base != 0 && uintptr_t(pointer) - base < rangeBytes;
  }

}  // namespace alaska::alloc::runs
