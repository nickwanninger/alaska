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

#include <errno.h>
#include <pthread.h>
#include <sys/mman.h>

namespace alaska::alloc {

  //=========================
  // Handle slabs
  //=========================

  static constexpr uintptr_t slabCount = (slabLimit - slabBase) / slabBytes;
  static constexpr uintptr_t wordBits = 64;

  // One bit per slab in the encodable range. Only reserveSlab and releaseSlab write it, under
  // slabLock. Readers use acquire loads, so a set bit means the slab memory is mapped.
  static uint64_t reservedSlabs[slabCount / wordBits];
  static pthread_mutex_t slabLock = PTHREAD_MUTEX_INITIALIZER;

  // The first slab index that a reservation tries. Earlier indices are reserved or are occupied
  // by other mappings.
  static uintptr_t nextSlab = 0;


  static void setSlabBit(uintptr_t index, bool reserved) {
    uint64_t mask = 1UL << (index % wordBits);
    uint64_t *word = &reservedSlabs[index / wordBits];

    if (reserved) {
      __atomic_fetch_or(word, mask, __ATOMIC_RELEASE);
    } else {
      __atomic_fetch_and(word, ~mask, __ATOMIC_RELEASE);
    }
  }


  enum class SlabMap { Mapped, Occupied, Failed };


  // Map the slab at `index`. Occupied means that another mapping uses some of the address range.
  static SlabMap mapSlab(uintptr_t index) {
    auto *address = reinterpret_cast<void *>(slabBase + index * slabBytes);
    void *memory = mmap(address, slabBytes, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (memory == address) {
      return SlabMap::Mapped;
    }
    if (memory == MAP_FAILED) {
      return errno == EEXIST ? SlabMap::Occupied : SlabMap::Failed;
    }

    // Kernels older than 4.17 treat MAP_FIXED_NOREPLACE as a hint and can map elsewhere.
    munmap(memory, slabBytes);
    return SlabMap::Occupied;
  }


  void *reserveSlab() {
    pthread_mutex_lock(&slabLock);

    void *slab = nullptr;
    for (uintptr_t index = nextSlab; index < slabCount; index++) {
      SlabMap result = mapSlab(index);
      if (result == SlabMap::Failed) {
        break;
      }

      if (result == SlabMap::Mapped) {
        setSlabBit(index, true);
        nextSlab = index + 1;
        slab = reinterpret_cast<void *>(slabBase + index * slabBytes);
        break;
      }
    }

    pthread_mutex_unlock(&slabLock);
    return slab;
  }


  void releaseSlab(void *slab) {
    uintptr_t index = (reinterpret_cast<uintptr_t>(slab) - slabBase) / slabBytes;

    pthread_mutex_lock(&slabLock);
    setSlabBit(index, false);
    munmap(slab, slabBytes);
    if (index < nextSlab) {
      nextSlab = index;
    }
    pthread_mutex_unlock(&slabLock);
  }


  bool isReservedSlab(uintptr_t address) {
    if (address < slabBase || address >= slabLimit) {
      return false;
    }

    uintptr_t index = (address - slabBase) / slabBytes;
    uint64_t word = __atomic_load_n(&reservedSlabs[index / wordBits], __ATOMIC_ACQUIRE);
    return (word >> (index % wordBits)) & 1;
  }



  //=========================
  // Object pages
  //=========================

  // Pages come from chunks so that most reservations need no system call.
  static constexpr uintptr_t chunkBytes = 4UL << 20;

  static pthread_mutex_t pageLock = PTHREAD_MUTEX_INITIALIZER;
  static uintptr_t chunkNext = 0;
  static uintptr_t chunkEnd = 0;


  // Map a chunk of chunkBytes aligned to pageBytes. Returns 0 when the system is out of memory.
  static uintptr_t mapChunk() {
    // Map one extra page, then trim the ends to the alignment.
    uintptr_t length = chunkBytes + pageBytes;
    void *memory =
        mmap(nullptr, length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED) {
      return 0;
    }

    uintptr_t start = reinterpret_cast<uintptr_t>(memory);
    uintptr_t aligned = (start + pageBytes - 1) & ~(pageBytes - 1);
    uintptr_t end = aligned + chunkBytes;
    if (aligned != start) {
      munmap(memory, aligned - start);
    }
    if (end != start + length) {
      munmap(reinterpret_cast<void *>(end), start + length - end);
    }
    return aligned;
  }


  void *reservePage() {
    pthread_mutex_lock(&pageLock);

    if (chunkNext == chunkEnd) {
      uintptr_t chunk = mapChunk();
      if (chunk != 0) {
        chunkNext = chunk;
        chunkEnd = chunk + chunkBytes;
      }
    }

    void *page = nullptr;
    if (chunkNext != chunkEnd) {
      page = reinterpret_cast<void *>(chunkNext);
      chunkNext += pageBytes;
    }

    pthread_mutex_unlock(&pageLock);
    return page;
  }


  void releasePage(void *page) { munmap(page, pageBytes); }



  //=========================
  // Owner tokens
  //=========================

  static uint64_t lastOwnerToken = 0;


  uint64_t newOwnerToken() { return __atomic_add_fetch(&lastOwnerToken, 1, __ATOMIC_RELAXED); }

}  // namespace alaska::alloc
