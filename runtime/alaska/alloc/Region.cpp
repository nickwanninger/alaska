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

#include <alaska/alloc/Region.hpp>

#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/mman.h>

namespace alaska::alloc {

  //=========================
  // Reserved ranges
  //=========================

  uintptr_t reserveRange(uintptr_t bytes, uintptr_t alignment) {
    // Map one extra alignment unit, then trim the ends.
    uintptr_t length = bytes + alignment;
    void *memory = mmap(nullptr, length, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (memory == MAP_FAILED) {
      return 0;
    }

    uintptr_t start = reinterpret_cast<uintptr_t>(memory);
    uintptr_t aligned = (start + alignment - 1) & ~(alignment - 1);
    uintptr_t end = aligned + bytes;
    if (aligned != start) {
      munmap(memory, aligned - start);
    }
    if (end != start + length) {
      munmap(reinterpret_cast<void *>(end), start + length - end);
    }
    return aligned;
  }



  //=========================
  // Handle slabs
  //=========================

  static constexpr uintptr_t slabCount = (slabLimit - slabBase) / slabBytes;
  static constexpr uintptr_t wordBits = 64;

  // One bit per slab in the encodable range. Only reserveSlab and releaseSlab write it, under
  // slabLock. Readers use relaxed loads (see isSlabBitSet).
  static uint64_t reservedSlabs[slabCount / wordBits];
  static pthread_mutex_t slabLock = PTHREAD_MUTEX_INITIALIZER;

  // The first slab index that a reservation tries. Every earlier index is reserved.
  static uintptr_t nextSlab = 0;

  // One past the highest index that a reservation returned. Written under slabLock.
  static uintptr_t highWater = 0;

  // True after the whole slab range is mapped. Slabs then need no system call: demand paging
  // supplies their memory.
  static bool rangeMapped = false;

  // The Yukon kernel module's device. When it backs the slab range, the module supplies the
  // memory of each slab on its first touch and points the HTLB at it.
  static int handleTableDevice = -1;


  // No fence: the bit says only that the slab is reserved. A reader gets an entry of the slab from
  // the thread that took it, and that hand-off orders the contents.
  static bool isSlabBitSet(uintptr_t index) {
    uint64_t word = __atomic_load_n(&reservedSlabs[index / wordBits], __ATOMIC_RELAXED);
    return (word >> (index % wordBits)) & 1;
  }


  static void setSlabBit(uintptr_t index, bool reserved) {
    uint64_t mask = 1UL << (index % wordBits);
    uint64_t *word = &reservedSlabs[index / wordBits];

    if (reserved) {
      __atomic_fetch_or(word, mask, __ATOMIC_RELEASE);
    } else {
      __atomic_fetch_and(word, ~mask, __ATOMIC_RELEASE);
    }
  }


  // Open /dev/alaska unless the build has no Yukon hardware or ALASKA_ANON_HANDLE_TABLE is set.
  // Returns -1 when the handle table uses anonymous memory.
  static int openHandleTableDevice() {
#if defined(__riscv) && !defined(ALASKA_YUKON_NO_HARDWARE)
    if (getenv("ALASKA_ANON_HANDLE_TABLE") == nullptr) {
      return open("/dev/alaska", O_RDWR);
    }
#endif
    return -1;
  }


  // Map the whole slab range once. Returns false if another mapping already uses part of it.
  static bool mapSlabRange() {
    auto *address = reinterpret_cast<void *>(slabBase);
    uintptr_t length = slabLimit - slabBase;

    // The kernel module allocates handle table memory on fault and keeps the table dense, so
    // slabs must be taken from the bottom of the range up. reserveSlab does that.
    handleTableDevice = openHandleTableDevice();
    void *memory;
    if (handleTableDevice >= 0) {
      memory = mmap(address, length, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED_NOREPLACE,
                    handleTableDevice, 0);
    } else {
      memory = mmap(address, length, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    }
    if (memory == address) {
      return true;
    }

    // Kernels older than 4.17 treat MAP_FIXED_NOREPLACE as a hint and can map elsewhere.
    if (memory != MAP_FAILED) {
      munmap(memory, length);
    }
    return false;
  }


  void *reserveSlab() {
    pthread_mutex_lock(&slabLock);

    if (!rangeMapped) {
      rangeMapped = mapSlabRange();
    }

    void *slab = nullptr;
    if (rangeMapped) {
      while (nextSlab < slabCount && isSlabBitSet(nextSlab)) {
        nextSlab++;
      }
      if (nextSlab < slabCount) {
        setSlabBit(nextSlab, true);
        slab = reinterpret_cast<void *>(slabBase + nextSlab * slabBytes);
        nextSlab++;
        if (nextSlab > highWater) {
          __atomic_store_n(&highWater, nextSlab, __ATOMIC_RELEASE);
        }
      }
    }

    pthread_mutex_unlock(&slabLock);
    return slab;
  }


  void releaseSlab(void *slab) {
    uintptr_t index = (reinterpret_cast<uintptr_t>(slab) - slabBase) / slabBytes;

    // Give anonymous memory back but keep the range mapped. The next touch reads zero. Device
    // memory stays: the module owns it.
    if (handleTableDevice < 0) {
      madvise(slab, slabBytes, MADV_DONTNEED);
    }

    pthread_mutex_lock(&slabLock);
    setSlabBit(index, false);
    if (index < nextSlab) {
      nextSlab = index;
    }
    pthread_mutex_unlock(&slabLock);
  }


  bool isReservedSlab(uintptr_t address) {
    if (address < slabBase || address >= slabLimit) {
      return false;
    }
    return isSlabBitSet((address - slabBase) / slabBytes);
  }


  uintptr_t slabHighWater() { return __atomic_load_n(&highWater, __ATOMIC_RELAXED); }


  int handleTableDescriptor() { return handleTableDevice; }



  //=========================
  // Object pages
  //=========================

  static pthread_mutex_t pageLock = PTHREAD_MUTEX_INITIALIZER;

  // The next page of the range that was never reserved.
  static uintptr_t pageNext = 0;

  // Released pages, linked through their first word.
  static void *freePages = nullptr;

  // Pages that reservePage returned and releasePage did not take back.
  static uintptr_t pagesUsed = 0;


  void *reservePage() {
    pthread_mutex_lock(&pageLock);

    if (pageRangeBase == 0) {
      pageNext = reserveRange(pageRangeBytes, pageBytes);
      __atomic_store_n(&pageRangeBase, pageNext, __ATOMIC_RELAXED);
    }

    void *page = nullptr;
    if (freePages) {
      page = freePages;
      freePages = *static_cast<void **>(page);
      // The link is the only word that a released page holds.
      *static_cast<void **>(page) = nullptr;
    } else if (pageRangeBase != 0 && pageNext < pageRangeBase + pageRangeBytes) {
      page = reinterpret_cast<void *>(pageNext);
      pageNext += pageBytes;
    }

    if (page) {
      __atomic_add_fetch(&pagesUsed, 1, __ATOMIC_RELAXED);
    }
    pthread_mutex_unlock(&pageLock);
    return page;
  }


  void releasePage(void *page) {
    madvise(page, pageBytes, MADV_DONTNEED);

    pthread_mutex_lock(&pageLock);
    *static_cast<void **>(page) = freePages;
    freePages = page;
    __atomic_sub_fetch(&pagesUsed, 1, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&pageLock);
  }


  uintptr_t pagesInUse() { return __atomic_load_n(&pagesUsed, __ATOMIC_RELAXED); }


  //=========================
  // Owner tokens
  //=========================

  static uint64_t lastOwnerToken = 0;


  uint64_t newOwnerToken() { return __atomic_add_fetch(&lastOwnerToken, 1, __ATOMIC_RELAXED); }

}  // namespace alaska::alloc
