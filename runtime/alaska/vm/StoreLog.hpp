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

  // The memory of the store: a log of blocks on 64 KB pages. A block goes to the end of the open
  // page, and a freed block leaves a hole that no other block fills. A page whose blocks are all
  // free is used again or goes back to the system. When the holes take too much memory, the log
  // copies the blocks of the sparsest pages to the end and frees those pages. So the memory
  // follows the live bytes, whatever sizes the blocks have, and a block has no header.
  //
  // The log can move blocks because only the owner has pointers to them. The owner gives three
  // functions to allocate():
  //   sizeOf(block)      the bytes of a block, live or free
  //   isLive(block)      false for a block that was freed
  //   moved(from, to)    `to` has the bytes of `from`: update every pointer to it
  // The caller holds the VM lock for every method.
  class StoreLog {
   public:
    static constexpr size_t pageBytes = 64 * 1024;
    static constexpr size_t maxBlock = 4096;


    // The bytes that a block takes in the log. Blocks start on 4-byte boundaries.
    static constexpr size_t round(size_t bytes) { return (bytes + 3) & ~size_t(3); }


    // Take `bytes` (at most maxBlock). The holes can take `slackPercent` of the live bytes before
    // the log compacts. Returns null if the system is out of memory.
    template <class SizeOf, class IsLive, class Moved>
    void *allocate(size_t bytes, uint32_t slackPercent, SizeOf sizeOf, IsLive isLive, Moved moved) {
      bytes = round(bytes);
      if (!hasRoom(bytes)) {
        if (!open()) {
          return nullptr;
        }
        for (int i = 0; i < pagesPerOpen && isSparse(slackPercent); i++) {
          if (!evacuate(sizeOf, isLive, moved)) {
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


    // Free a block. Mark it for isLive() first.
    void release(void *block, size_t bytes) {
      bytes = round(bytes);
      uint32_t page = pageOf(block);
      live[page] -= uint32_t(bytes);
      totalLive -= bytes;
      if (live[page] == 0 && page != openPage) {
        freePage(page);
      }
    }


    // The memory of the pages in use, and of the free pages that the log keeps.
    size_t memory() const { return (pagesInUse + cachedPages) * pageBytes; }


   private:
    // Page 0 is never used, so 0 means no page.
    static constexpr uint32_t maxPages = 1 << 17;
    // The most pages to evacuate each time a page opens. It bounds the work of one allocation.
    static constexpr int pagesPerOpen = 4;
    // Free pages that stay resident, so that a new page needs no system call and no page faults.
    static constexpr uint32_t maxCached = 4;

    uintptr_t base = 0;
    uint32_t nextPage = 1;
    uint32_t openPage = 0;
    uint32_t freeHead = 0;
    uint32_t cachedPages = 0;
    size_t pagesInUse = 0;
    size_t totalLive = 0;
    uint32_t live[maxPages]{};      // the bytes of the live blocks
    uint32_t fill[maxPages]{};      // the offset of the next block
    uint32_t nextFree[maxPages]{};  // the list of free pages
    bool isCached[maxPages]{};


    uint32_t pageOf(const void *block) const {
      return uint32_t((reinterpret_cast<uintptr_t>(block) - base) / pageBytes);
    }

    char *addressOf(uint32_t page) const {
      return reinterpret_cast<char *>(base) + page * pageBytes;
    }


    bool hasRoom(size_t bytes) const {
      return openPage != 0 && fill[openPage] + bytes <= pageBytes;
    }


    // Call only if the open page has room.
    void *append(size_t bytes) {
      void *block = addressOf(openPage) + fill[openPage];
      fill[openPage] += uint32_t(bytes);
      live[openPage] += uint32_t(bytes);
      totalLive += bytes;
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


    // Copy the live blocks of the sparsest page to the end of the log. Returns false if no page is
    // less than 90 % live: the copies would cost more than the memory is worth.
    template <class SizeOf, class IsLive, class Moved>
    bool evacuate(SizeOf sizeOf, IsLive isLive, Moved moved) {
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

      uint32_t end = fill[victim];
      for (uint32_t offset = 0; offset < end;) {
        char *from = addressOf(victim) + offset;
        size_t bytes = round(sizeOf(from));
        offset += uint32_t(bytes);
        if (!isLive(from)) {
          continue;
        }
        if (!hasRoom(bytes) && !open()) {
          return false;
        }
        void *to = append(bytes);
        __builtin_memcpy(to, from, bytes);
        moved(from, to);
        // The last block frees the page. The loop ends before it reads the page again.
        release(from, bytes);
        if (live[victim] == 0) {
          break;
        }
      }
      return true;
    }
  };

}  // namespace alaska::vm
