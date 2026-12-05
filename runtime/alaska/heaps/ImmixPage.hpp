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

#include <alaska/handles/ObjectHeader.hpp>
#include <alaska/heaps/HeapPage.hpp>
#include <alaska/heaps/SizeClass.hpp>

namespace alaska {

  // The heap design that ThreadCache allocates from. true: ImmixPage, false:
  // SizedPage. A constant, so that the alaska commit names the heap of a run.
  static constexpr bool use_immix_heap = true;


  // Counters of the ImmixPage slow paths, for all threads (not atomic). With
  // ALASKA_IMMIX_STATS set, the runtime prints them at exit as one line
  // "ALASKA_IMMIX key=value ...".
  struct ImmixStats {
    uint64_t refills = 0;         // calls to ThreadCache::immix_refill
    uint64_t active_holes = 0;    // holes found in the active page
    uint64_t recycled_pages = 0;  // pages taken from the recycle list
    uint64_t recycle_misses = 0;  // recycled pages with no hole for the request
    uint64_t heap_pages = 0;      // pages taken from the global heap
    uint64_t full_walks = 0;      // walks of the full list for remote frees
    uint64_t hole_bytes = 0;      // the bytes of all holes taken
    uint64_t scanned_words = 0;   // extra bitmap words that a hole search read
  };
  extern ImmixStats immix_stats;


  // A bump region of an ImmixPage: [cursor, limit) is free, in whole lines.
  struct ImmixHole {
    char *cursor = nullptr;
    char *limit = nullptr;
  };


  // An ImmixPage holds objects of all sizes below max_large_size. The page is
  // split into lines of line_size bytes. Each line has a count of the objects
  // that overlap it, so a line is free when its count is 0. A bitmap marks the
  // free lines, and the owner thread finds a hole (a run of free lines) with a
  // bit scan. The owner takes a hole, bump allocates in it, and returns it
  // before it takes the next one. The lines of the hole that it holds are not
  // in the bitmap; return_hole() puts back the lines that have no objects.
  //
  // An object keeps its ObjectHeader. Its slot is the size rounded up to 16
  // plus the header, the same as the SizedPage stride below max_small_size,
  // so the data is 8-aligned.
  //
  // Only the owner thread changes the counts and the bitmap. A free from
  // another thread goes to the remote list, and the owner applies it in
  // drain_remote().
  class ImmixPage final : public alaska::HeapPage {
   public:
    static constexpr size_t line_shift = 7;
    static constexpr size_t line_size = 1LU << line_shift;
    static constexpr size_t num_lines = alaska::page_size / line_size;
    static constexpr size_t num_words = num_lines / 64;

    ImmixPage(void *backing_memory);
    ~ImmixPage(void) override;

    // The slot size of an object of `size` bytes, header included.
    static inline size_t slot_size(size_t size) {
      return ((size + 15) & ~15LU) + sizeof(ObjectHeader);
    }

    // Count the lines that the slot [slot, slot + bytes) overlaps. The caller
    // took the slot from the hole of this page.
    inline void add_object(char *slot, size_t bytes);

    // Take the first hole at or after `from` that fits `bytes`, and hold its
    // lines until return_hole(). Returns a hole with a null cursor if no hole
    // fits. The page holds at most one hole at a time.
    ImmixHole take_hole(char *from, size_t bytes);
    // Put the lines of the held hole that have no objects back in the bitmap.
    void return_hole(void);

    // The start of the first line, where a scan of the whole page starts.
    char *first_line(void) const { return (char *)memory + line_size; }

    // Make this the page that the owner allocates from, or stop that.
    // deactivate() returns the held hole.
    void activate(void) { m_active = true; }
    void deactivate(void);
    bool is_active(void) const { return m_active; }

    // The number of free lines, not counting the lines of the held hole.
    size_t free_lines(void) const { return m_free_lines; }

    // Free the object at `ptr`. The caller owns this page. Returns the number
    // of lines that became free.
    long release_object(void *ptr) { return remove_object(ObjectHeader::from(ptr)); }

    // The owner keeps a page with immix_config.recycle_lines free lines on its recycle list.
    bool is_recyclable(void) const { return m_recyclable; }
    void set_recyclable(bool r) { m_recyclable = r; }

    // Apply the frees that other threads put on the remote list.
    long drain_remote(void);
    bool has_remote(void) const { return __atomic_load_n(&m_remote, __ATOMIC_RELAXED) != nullptr; }

    void *alloc(const alaska::Mapping &m, alaska::AlignedSize size) override { return nullptr; }
    bool release_local(const alaska::Mapping &m, void *ptr) override;
    bool release_remote(const alaska::Mapping &m, void *ptr) override;
    size_t available(void) override { return m_free_lines * line_size; }

   private:
    // Remove the slot of `h` from the line counts. Returns the number of
    // lines that became free.
    long remove_object(ObjectHeader *h);

    inline size_t line_of(const char *p) const {
      return (size_t)(p - (char *)memory) >> line_shift;
    }
    inline void set_free(size_t l) { m_free[l / 64] |= 1LU << (l % 64); }

    // The first line at or after `l` whose free bit is `value`, or num_lines.
    size_t next_line(size_t l, bool value) const;

    // Objects per line. A line overlaps at most line_size / 24 + 1 slots.
    uint8_t m_count[num_lines];
    // Bit l is set when line l has no objects and is not in the held hole.
    uint64_t m_free[num_words];
    size_t m_free_lines = 0;
    // The lines [m_hole_lo, m_hole_hi) of the held hole.
    uint32_t m_hole_lo = 0;
    uint32_t m_hole_hi = 0;
    bool m_active = false;
    bool m_recyclable = false;

    // Frees from other threads, linked through the first word of the object data.
    ObjectHeader *m_remote = nullptr;

   public:
    // Membership in the owner's lists of recyclable and full pages.
    struct list_head recycle_list;
  };


  // Settings of the ImmixPage heap. The Heap constructor reads them from
  // ALASKA_IMMIX="recycle=N,min_hole=N" (either key may be left out).
  struct ImmixConfig {
    // The free lines that put a page on its owner's recycle list.
    size_t recycle_lines = ImmixPage::num_lines / 8;
    // take_hole() skips holes with fewer lines than this.
    size_t min_hole_lines = 1;
  };
  extern ImmixConfig immix_config;

  // Parse ALASKA_IMMIX into immix_config. Aborts on a bad value.
  void immix_config_from_env(void);


  inline void ImmixPage::add_object(char *slot, size_t bytes) {
    size_t first = line_of(slot);
    size_t last = line_of(slot + bytes - 1);

    m_count[first]++;
    for (size_t l = first + 1; l <= last; l++) {
      m_count[l]++;
    }
  }

}  // namespace alaska
