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

#include <alaska/heaps/ImmixPage.hpp>
#include <alaska/util/Logger.hpp>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace alaska {

  ImmixStats immix_stats;

  static void __attribute__((destructor)) immix_print_stats(void) {
    if (getenv("ALASKA_IMMIX_STATS") == nullptr) return;
    auto &s = immix_stats;
    fprintf(stderr,
            "ALASKA_IMMIX refills=%lu active_holes=%lu recycled_pages=%lu recycle_misses=%lu "
            "heap_pages=%lu full_walks=%lu hole_bytes=%lu scanned_lines=%lu\n",
            s.refills, s.active_holes, s.recycled_pages, s.recycle_misses, s.heap_pages,
            s.full_walks, s.hole_bytes, s.scanned_lines);
  }


  ImmixPage::ImmixPage(void *backing_memory)
      : HeapPage(backing_memory) {
    memset(m_count, 0, sizeof(m_count));
    // Line 0 holds the HeapPageHeader. A count that never drops to 0 keeps
    // it out of every hole.
    m_count[0] = 1;
    m_free_lines = num_lines - 1;
    recycle_list = LIST_HEAD_INIT(recycle_list);
  }


  ImmixPage::~ImmixPage(void) {}



  ImmixHole ImmixPage::find_hole(char *from, size_t bytes) {
    size_t l = line_of(from);
    size_t lines_needed = (bytes + line_size - 1) >> line_shift;

    while (l < num_lines) {
      // Skip used lines.
      while (l < num_lines && m_count[l] != 0) {
        l++;
      }

      size_t start = l;
      while (l < num_lines && m_count[l] == 0) {
        l++;
      }

      if (l - start >= lines_needed) {
        immix_stats.scanned_lines += l - line_of(from);
        char *base = (char *)memory;
        return ImmixHole{base + (start << line_shift), base + (l << line_shift)};
      }
    }

    immix_stats.scanned_lines += num_lines - line_of(from);
    return ImmixHole{};
  }


  void ImmixPage::deactivate(void) {
    m_active = false;

    size_t free = 0;
    for (size_t l = 0; l < num_lines; l++) {
      free += m_count[l] == 0;
    }
    m_free_lines = free;
  }



  long ImmixPage::remove_object(ObjectHeader *h) {
    char *slot = (char *)h;
    size_t first = line_of(slot);
    size_t last = line_of(slot + h->real_object_size() - 1);
    h->handle_id = 0;

    long freed = 0;
    for (size_t l = first; l <= last; l++) {
      ALASKA_ASSERT(m_count[l] != 0, "ImmixPage line count underflow");
      freed += --m_count[l] == 0;
    }

    // An active page counts its free lines in deactivate().
    if (!m_active) m_free_lines += freed;
    return freed;
  }


  bool ImmixPage::release_local(const alaska::Mapping &m, void *ptr) {
    remove_object(ObjectHeader::from(ptr));
    return true;
  }


  bool ImmixPage::release_remote(const alaska::Mapping &m, void *ptr) {
    auto *h = ObjectHeader::from(ptr);
    auto **next = (ObjectHeader **)h->data();

    *next = __atomic_load_n(&m_remote, __ATOMIC_RELAXED);
    while (
        !__atomic_compare_exchange_n(&m_remote, next, h, 1, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
    }
    return true;
  }


  long ImmixPage::drain_remote(void) {
    ObjectHeader *h = __atomic_exchange_n(&m_remote, nullptr, __ATOMIC_ACQUIRE);

    long count = 0;
    while (h != nullptr) {
      ObjectHeader *next = *(ObjectHeader **)h->data();
      remove_object(h);
      h = next;
      count++;
    }
    return count;
  }

}  // namespace alaska
