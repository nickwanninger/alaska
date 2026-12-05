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
    uint64_t scanned_lines = 0;   // lines that find_hole examined
  };
  extern ImmixStats immix_stats;


  // A bump region of an ImmixPage: [cursor, limit) is free, in whole lines.
  struct ImmixHole {
    char *cursor = nullptr;
    char *limit = nullptr;
  };


  // An ImmixPage holds objects of all sizes below max_large_size. The page is
  // split into lines of line_size bytes. Each line has a count of the objects
  // that overlap it, so a line is free when its count is 0. The owner thread
  // bump allocates in a hole (a run of free lines) and finds the next hole by
  // a scan of the counts. An object keeps its ObjectHeader. Its slot is the
  // size rounded up to 16 plus the header, the same as the SizedPage stride
  // below max_small_size, so the data is 8-aligned.
  //
  // Only the owner thread changes the counts. A free from another thread goes
  // to the remote list, and the owner applies it in drain_remote().
  class ImmixPage final : public alaska::HeapPage {
   public:
    static constexpr size_t line_shift = 7;
    static constexpr size_t line_size = 1LU << line_shift;
    static constexpr size_t num_lines = alaska::page_size / line_size;

    ImmixPage(void *backing_memory);
    ~ImmixPage(void) override;

    // The slot size of an object of `size` bytes, header included.
    static inline size_t slot_size(size_t size) {
      return ((size + 15) & ~15LU) + sizeof(ObjectHeader);
    }

    // Count the lines that the slot [slot, slot + bytes) overlaps. The caller
    // took the slot from a hole of this page.
    inline void add_object(char *slot, size_t bytes);

    // Find the first hole at or after `from` that fits `bytes`. Returns a hole
    // with a null cursor if no hole fits.
    ImmixHole find_hole(char *from, size_t bytes);

    // The start of the first line, where a scan of the whole page starts.
    char *first_line(void) const { return (char *)memory + line_size; }

    // Make this the page that the owner allocates from, or stop that. An
    // active page does not count free lines; deactivate() counts them again.
    void activate(void) { m_active = true; }
    void deactivate(void);
    bool is_active(void) const { return m_active; }

    // The number of free lines. Correct only while the page is not active.
    size_t free_lines(void) const { return m_free_lines; }

    // Free the object at `ptr`. The caller owns this page. Returns the number
    // of lines that became free.
    long release_object(void *ptr) { return remove_object(ObjectHeader::from(ptr)); }

    // The owner keeps a page with recycle_threshold free lines on its recycle list.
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

    // Objects per line. A line overlaps at most line_size / 24 + 1 slots.
    uint8_t m_count[num_lines];
    size_t m_free_lines = 0;
    bool m_active = false;
    bool m_recyclable = false;

    // Frees from other threads, linked through the first word of the object data.
    ObjectHeader *m_remote = nullptr;

   public:
    // Membership in the owner's lists of recyclable and full pages.
    struct list_head recycle_list;
    // The free lines that put a full page back on the recycle list.
    static constexpr size_t recycle_threshold = num_lines / 8;
  };


  inline void ImmixPage::add_object(char *slot, size_t bytes) {
    size_t first = line_of(slot);
    size_t last = line_of(slot + bytes - 1);

    m_count[first]++;
    for (size_t l = first + 1; l <= last; l++) {
      m_count[l]++;
    }
  }

}  // namespace alaska
