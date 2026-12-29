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

#include <alaska/alloc/Region.hpp>
#include <stddef.h>
#include <stdint.h>
#include <sys/mman.h>

namespace alaska::vm {

  // The memory of the store: 64 KB pages of blocks. A new block takes the hole of a freed block of
  // the same size if there is one, and otherwise goes to the end of the open page. A page whose
  // blocks are all free is used again or goes back to the system. When the holes that no block can
  // take use too much memory, the log copies the blocks of the sparsest pages elsewhere and frees
  // those pages. So the memory follows the live bytes, whatever sizes the blocks have.
  //
  // A block has no header of its own: `Owner` can tell its size from its first 4 bytes, also after
  // it was freed. The log can move blocks because only the owner has pointers to them. The caller
  // holds the VM lock for every method. Owner has these static functions:
  //   size_t sizeOf(const void *block)     the bytes of a block, live or free
  //   bool isLive(const void *block)       false for a block that was freed
  //   void moved(void *from, void *to)     `to` has the bytes of `from`: update every pointer to it
  template <class Owner>
  class StoreLog {
   public:
    static constexpr size_t pageBytes = 64 * 1024;
    static constexpr size_t maxBlock = 4096;
    // A free block keeps its first 4 bytes and holds two links.
    static constexpr size_t minBlock = 12;


    // The bytes that a block takes in the log. Blocks start on 4-byte boundaries.
    static constexpr size_t round(size_t bytes) {
      return bytes < minBlock ? minBlock : (bytes + 3) & ~size_t(3);
    }


    // Take `bytes` (at most maxBlock). The holes can take `slackPercent` of the live bytes before
    // the log compacts. This can move other blocks. Returns null if the system is out of memory.
    void *allocate(size_t bytes, uint32_t slackPercent) {
      bytes = round(bytes);
      if (void *hole = takeHole(bytes)) {
        return hole;
      }
      if (!hasRoom(bytes)) {
        if (!open()) {
          return nullptr;
        }
        for (int i = 0; i < pagesPerOpen && isSparse(slackPercent); i++) {
          if (!evacuateSparsest()) {
            break;
          }
        }
        // The copies can fill the page that this call opened.
        if (!hasRoom(bytes) && !open()) {
          return nullptr;
        }
      }
      return append(bytes);
    }


    // Free a block. The owner marks it for isLive() first.
    void release(void *block) {
      size_t bytes = round(Owner::sizeOf(block));
      uint32_t page = pageOf(block);
      live[page] -= uint32_t(bytes);
      totalLive -= bytes;
      addHole(block, bytes);
      if (live[page] == 0 && page != openPage) {
        dropHoles(page);
        freePage(page);
      }
    }


    // The memory of the pages in use, and of the free pages that the log keeps.
    size_t memory() const { return (pagesInUse + cachedPages) * pageBytes; }


   private:
    // Page 0 is never used, so page 0 and position 0 mean none.
    static constexpr uint32_t maxPages = 1 << 17;
    // The most pages to evacuate each time a page opens. It bounds the work of one allocation.
    static constexpr int pagesPerOpen = 4;
    // Free pages that stay resident, so that a new page needs no system call and no page faults.
    static constexpr uint32_t maxCached = 4;

    // A free block. A position is an offset from `base` in units of 4 bytes.
    struct Hole {
      uint32_t header;  // the owner's: sizeOf reads it
      uint32_t next;
      uint32_t previous;
    };
    static_assert(sizeof(Hole) == minBlock);
    static_assert(uint64_t(maxPages) * pageBytes / 4 <= 1UL << 32);

    uintptr_t base = 0;
    uint32_t nextPage = 1;
    uint32_t openPage = 0;
    uint32_t freeHead = 0;
    uint32_t cachedPages = 0;
    size_t pagesInUse = 0;
    size_t totalLive = 0;
    uint32_t holes[maxBlock / 4 + 1]{};  // the first hole of each size, by size / 4
    uint32_t live[maxPages]{};           // the bytes of the live blocks
    uint32_t fill[maxPages]{};           // the offset of the end of the last block
    uint32_t nextFree[maxPages]{};       // the list of free pages
    bool isCached[maxPages]{};


    uint32_t pageOf(const void *block) const {
      return uint32_t((reinterpret_cast<uintptr_t>(block) - base) / pageBytes);
    }

    char *addressOf(uint32_t page) const {
      return reinterpret_cast<char *>(base) + page * pageBytes;
    }

    uint32_t positionOf(const void *block) const {
      return uint32_t((reinterpret_cast<uintptr_t>(block) - base) / 4);
    }

    Hole *holeAt(uint32_t position) const {
      return reinterpret_cast<Hole *>(base + uintptr_t(position) * 4);
    }


    //=========================
    // Holes
    //=========================

    void addHole(void *block, size_t bytes) {
      auto *hole = static_cast<Hole *>(block);
      uint32_t position = positionOf(block);
      uint32_t &head = holes[bytes / 4];
      hole->next = head;
      hole->previous = 0;
      if (head != 0) {
        holeAt(head)->previous = position;
      }
      head = position;
    }


    void dropHole(Hole *hole, size_t bytes) {
      if (hole->previous != 0) {
        holeAt(hole->previous)->next = hole->next;
      } else {
        holes[bytes / 4] = hole->next;
      }
      if (hole->next != 0) {
        holeAt(hole->next)->previous = hole->previous;
      }
    }


    // Take a hole of exactly `bytes`, or return null.
    void *takeHole(size_t bytes) {
      uint32_t head = holes[bytes / 4];
      if (head == 0) {
        return nullptr;
      }
      Hole *hole = holeAt(head);
      dropHole(hole, bytes);
      count(pageOf(hole), bytes);
      return hole;
    }


    // Take the holes of a page out of the lists, so that no block goes there.
    void dropHoles(uint32_t page) {
      for (uint32_t offset = 0; offset < fill[page];) {
        char *block = addressOf(page) + offset;
        size_t bytes = round(Owner::sizeOf(block));
        if (!Owner::isLive(block)) {
          dropHole(reinterpret_cast<Hole *>(block), bytes);
        }
        offset += uint32_t(bytes);
      }
    }


    //=========================
    // Pages
    //=========================

    void count(uint32_t page, size_t bytes) {
      live[page] += uint32_t(bytes);
      totalLive += bytes;
    }


    bool hasRoom(size_t bytes) const {
      return openPage != 0 && fill[openPage] + bytes <= pageBytes;
    }


    // Call only if the open page has room.
    void *append(size_t bytes) {
      void *block = addressOf(openPage) + fill[openPage];
      fill[openPage] += uint32_t(bytes);
      count(openPage, bytes);
      return block;
    }


    // Make another page the open one.
    bool open() {
      if (base == 0) {
        base = alloc::reserveRange(maxPages * pageBytes, pageBytes);
        if (base == 0) {
          return false;
        }
      }
      uint32_t old = openPage;
      uint32_t page = freeHead;
      if (page != 0) {
        freeHead = nextFree[page];
        if (isCached[page]) {
          isCached[page] = false;
          cachedPages--;
        }
      } else if (nextPage < maxPages) {
        page = nextPage++;
      } else {
        return false;
      }
      fill[page] = 0;
      live[page] = 0;
      pagesInUse++;
      openPage = page;
      if (old != 0 && live[old] == 0) {
        dropHoles(old);
        freePage(old);
      }
      return true;
    }


    void freePage(uint32_t page) {
      pagesInUse--;
      if (cachedPages < maxCached) {
        isCached[page] = true;
        cachedPages++;
      } else {
        madvise(addressOf(page), pageBytes, MADV_DONTNEED);
      }
      nextFree[page] = freeHead;
      freeHead = page;
    }


    // True if the holes take more than the slack. The open page is not full yet, so it and one
    // more page do not count.
    bool isSparse(uint32_t slackPercent) const {
      return (pagesInUse - 1) * pageBytes > totalLive * (100 + slackPercent) / 100 + pageBytes;
    }


    // Copy the live blocks of the sparsest page to other pages, and free it. Returns false if no
    // page is less than 90 % live: the copies would cost more than the memory is worth.
    bool evacuateSparsest() {
      uint32_t victim = 0;
      uint32_t least = pageBytes * 9 / 10;
      for (uint32_t page = 1; page < nextPage; page++) {
        if (live[page] != 0 && live[page] < least && page != openPage) {
          victim = page;
          least = live[page];
        }
      }
      if (victim == 0) {
        return false;
      }

      dropHoles(victim);
      uint32_t end = fill[victim];
      for (uint32_t offset = 0; offset < end;) {
        char *from = addressOf(victim) + offset;
        size_t bytes = round(Owner::sizeOf(from));
        offset += uint32_t(bytes);
        if (!Owner::isLive(from)) {
          continue;
        }
        void *to = takeHole(bytes);
        if (to == nullptr) {
          if (!hasRoom(bytes) && !open()) {
            fatalOutOfPages();
          }
          to = append(bytes);
        }
        __builtin_memcpy(to, from, bytes);
        Owner::moved(from, to);
        live[victim] -= uint32_t(bytes);
        totalLive -= bytes;
      }
      freePage(victim);
      return true;
    }


    // The victim has no holes in the lists any more, so it cannot stay half copied.
    [[noreturn]] static void fatalOutOfPages() { __builtin_trap(); }
  };

}  // namespace alaska::vm
