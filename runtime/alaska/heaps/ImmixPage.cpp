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
  ImmixConfig immix_config;


  void immix_config_from_env(void) {
    const char *env = getenv("ALASKA_IMMIX");
    if (env == nullptr) return;

    const char *p = env;
    while (*p != '\0') {
      size_t klen = strcspn(p, "=,");
      if (p[klen] != '=') {
        alaska::printf("ALASKA_IMMIX: expected key=value in '%s'. Aborting.\n", env);
        abort();
      }
      char *end = nullptr;
      unsigned long value = strtoul(p + klen + 1, &end, 10);
      if (end == p + klen + 1 || (*end != ',' && *end != '\0') || value == 0 ||
          value >= ImmixPage::num_lines) {
        alaska::printf("ALASKA_IMMIX: '%.*s' needs a value from 1 to %zu in '%s'. Aborting.\n",
                       (int)klen, p, ImmixPage::num_lines - 1, env);
        abort();
      }

      if (klen == 7 && strncmp(p, "recycle", 7) == 0) {
        immix_config.recycle_lines = value;
      } else if (klen == 8 && strncmp(p, "min_hole", 8) == 0) {
        immix_config.min_hole_lines = value;
      } else {
        alaska::printf("ALASKA_IMMIX: unknown key '%.*s' (recycle, min_hole). Aborting.\n",
                       (int)klen, p);
        abort();
      }
      p = *end == ',' ? end + 1 : end;
    }
  }

  static void __attribute__((destructor)) immix_print_stats(void) {
    if (getenv("ALASKA_IMMIX_STATS") == nullptr) return;
    auto &s = immix_stats;
    fprintf(stderr,
            "ALASKA_IMMIX recycle=%zu min_hole=%zu refills=%lu active_holes=%lu recycled_pages=%lu "
            "recycle_misses=%lu "
            "heap_pages=%lu full_walks=%lu hole_bytes=%lu scanned_words=%lu\n",
            immix_config.recycle_lines, immix_config.min_hole_lines, s.refills, s.active_holes,
            s.recycled_pages, s.recycle_misses, s.heap_pages, s.full_walks, s.hole_bytes,
            s.scanned_words);
  }


  ImmixPage::ImmixPage(void *backing_memory)
      : HeapPage(backing_memory) {
    memset(m_count, 0, sizeof(m_count));
    memset(m_free, 0xff, sizeof(m_free));
    // Line 0 holds the HeapPageHeader. A count that never drops to 0 keeps
    // it out of every hole.
    m_count[0] = 1;
    m_free[0] &= ~1LU;
    m_free_lines = num_lines - 1;
    recycle_list = LIST_HEAD_INIT(recycle_list);
  }


  ImmixPage::~ImmixPage(void) {}



  size_t ImmixPage::next_line(size_t l, bool value) const {
    if (l >= num_lines) return num_lines;

    size_t w = l / 64;
    uint64_t flip = value ? 0 : ~0LU;
    uint64_t word = (m_free[w] ^ flip) & (~0LU << (l % 64));
    while (word == 0) {
      immix_stats.scanned_words++;
      if (++w == num_words) return num_lines;
      word = m_free[w] ^ flip;
    }
    return w * 64 + __builtin_ctzl(word);
  }


  ImmixHole ImmixPage::take_hole(char *from, size_t bytes) {
    ALASKA_ASSERT(m_hole_lo == m_hole_hi, "ImmixPage holds a hole already");
    size_t lines_needed = (bytes + line_size - 1) >> line_shift;

    size_t l = line_of(from);
    while (true) {
      size_t start = next_line(l, true);
      if (start == num_lines) return ImmixHole{};
      l = next_line(start, false);
      if (l - start < lines_needed || l - start < immix_config.min_hole_lines) continue;

      // Hold the lines: clear their free bits.
      for (size_t i = start; i < l; i++) {
        m_free[i / 64] &= ~(1LU << (i % 64));
      }
      m_free_lines -= l - start;
      m_hole_lo = start;
      m_hole_hi = l;

      char *base = (char *)memory;
      return ImmixHole{base + (start << line_shift), base + (l << line_shift)};
    }
  }


  void ImmixPage::return_hole(void) {
    for (size_t l = m_hole_lo; l < m_hole_hi; l++) {
      if (m_count[l] == 0) {
        set_free(l);
        m_free_lines++;
      }
    }
    m_hole_lo = m_hole_hi = 0;
  }


  void ImmixPage::deactivate(void) {
    return_hole();
    m_active = false;
  }



  long ImmixPage::remove_object(ObjectHeader *h) {
    char *slot = (char *)h;
    size_t first = line_of(slot);
    size_t last = line_of(slot + h->real_object_size() - 1);
    h->handle_id = 0;

    // No branch depends on the counts: whether a line becomes free is not
    // predictable, and a mispredict costs more than the bit operations.
    long freed = 0;
    for (size_t l = first; l <= last; l++) {
      ALASKA_ASSERT(m_count[l] != 0, "ImmixPage line count underflow");
      uint64_t empty = --m_count[l] == 0;
      // A line of the held hole goes back to the bitmap in return_hole().
      uint64_t in_hole = l - m_hole_lo < (size_t)(m_hole_hi - m_hole_lo);
      uint64_t now_free = empty & (in_hole ^ 1);
      m_free[l / 64] |= now_free << (l % 64);
      freed += now_free;
    }

    m_free_lines += freed;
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
