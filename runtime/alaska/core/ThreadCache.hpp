/*
 * This file is part of the Alaska Handle-Based Memory Management System
 *
 * Copyright (c) 2024, Nick Wanninger <ncw@u.northwestern.edu>
 * Copyright (c) 2024, The Constellation Project
 * All rights reserved.
 *
 * This is free software.  You are permitted to use, redistribute,
 * and modify it as specified in the file "LICENSE".
 */

#pragma once

#include <alaska/heaps/Heap.hpp>
#include <alaska/heaps/HeapPage.hpp>
#include <alaska/heaps/ImmixPage.hpp>
#include <alaska/handles/HandleTable.hpp>

#include <alaska/handles/ObjectHeader.hpp>
#include <alaska/alaska.hpp>
#include "ck/lock.h"
#include <alaska/util/RateCounter.hpp>


#define TC_ALIGNED(p) ((__typeof__(p))__builtin_assume_aligned((p), sizeof(uintptr_t)))

namespace alaska {

  struct Runtime;

  // A ThreadCache is the class which manages the thread-private
  // allocations out of a shared heap. The core runtime itself does
  // *not* manage where thread caches are used. It is assumed
  // something else manages storing a pointer to a ThreadCache in some
  // thread-local variable
  class ThreadCache final : public alaska::PersistentAllocation {
   protected:
    friend class LockedThreadCache;
    friend alaska::Runtime;
    friend alaska::HeapPage;


    // Just an id for this thread cache assigned by the runtime upon creation. It's mostly
    // meaningless, meant for debugging.
    int id;


    // How many calls to the generic allocator have we had since the last 'collection'?
    long generic_count = 0;
    long generic_collect_count = 0;

    // A reference to the global runtime. This is here mainly to gain
    // access to the HandleTable and the Heap.
    alaska::Runtime &runtime;

    // Each ThreadCache now manages its own handle slab directly.
    // When the current slab is exhausted, the ThreadCache requests a new one from the HandleTable.
    alaska::HandleSlab *current_slab = nullptr;

   public:
    // A lock which is used to control access to this heap page. Mostly used to control
    // race conditions around barriers, as the rest of the heap can only be accessed through
    // a locked thread cache as a mediator
    ck::mutex lock;


    // Track allocation and free rates
    alaska::RateCounter allocation_rate;
    alaska::RateCounter free_rate;


    // How often are we getting a new heap or handle table?
    alaska::RateCounter heap_churn;
    alaska::RateCounter handle_table_churn;

   private:
    // Each thread cache owns a set of pages per size class. Following mimalloc's
    // model, pages are kept locally until thread exit — no return-during-rotation.
    // The active page is the current allocation target; rest holds full pages that
    // may be revived when remote frees arrive.
    struct SizeClassBin {
      alaska::SizedPage *active = nullptr;  // current allocation target
      struct list_head rest;                // other owned pages (via HeapPage::tc_list)
    };
    SizeClassBin bins[alaska::num_size_classes];

    // The ImmixPage heap (use_immix_heap). The hole is a bump region of the
    // active page. The thread owns the other pages too: a page with at least
    // immix_config.recycle_lines free lines is on immix_recycle, the rest
    // are on immix_full.
    alaska::ImmixHole immix_hole;
    alaska::ImmixPage *immix_active = nullptr;
    struct list_head immix_recycle;
    struct list_head immix_full;

   public:
    ThreadCache(int id, alaska::Runtime &rt);
    ~ThreadCache();


    // Allocating data from a threadcache is broken into two
    // steps. First, we allocate a handle from the handle table. Then,
    // we allocate the data. Both of these steps have a 'fast path'
    // and a generic 'slow path'.  The core of both of the fast paths
    // is that they attempt to allocate by popping off a linked list.
    // If the linked list is empty, (or there is some other failure,
    // such as missing a HeapPage) then we drop into the generic slow
    // path.

    // Allocate a new handle table mapping
    alaska::Mapping *new_mapping(void);
    alaska::Mapping *new_mapping_generic(void);
    void free_mapping(alaska::Mapping *);


    alaska::ObjectHeader *allocate_object(size_t size, alaska::Mapping &mapping);
    alaska::ObjectHeader *allocate_object_generic(size_t size, alaska::Mapping &mapping);

    // Handle allocation and deallocation routines.
    void *halloc(size_t size) alaska_attr_malloc;
    void *halloc_generic(size_t size, alaska::Mapping &m) alaska_attr_malloc;
    void *halloc_generic_empty_ht(size_t size) alaska_attr_malloc;


    void *hrealloc(void *handle, size_t new_size) alaska_attr_malloc;
    void hfree(void *handle);


    // Non-handle allocation and deallocation routines.
    //    These routines are for 'baseline' measurements with our allocator, and
    //    shows the overhead of using handles with the same underlying
    //    allocator.
    // You SHOULD NOT use this function *and* the handle allocation routine
    // in the same execution context, as it will likely cause bugs.
    void *malloc_generic(size_t size, alaska::Mapping &m) alaska_attr_malloc;
    void *malloc(size_t size, bool zero = false) alaska_attr_malloc;
    void *halloc_aligned(size_t align, size_t size) alaska_attr_malloc;
    void *malloc_aligned(size_t align, size_t size) alaska_attr_malloc;
    void *realloc(void *ptr, size_t new_size) alaska_attr_malloc;
    void free(void *ptr);


    int get_id(void) const { return this->id; }
    size_t get_size(void *handle);


    static ThreadCache *current() noexcept;

    void dump_info(FILE *f);

   private:
    alaska::Mapping *reverse_lookup(void *heap_ptr);

    void maybe_collect(size_t size);

    // Rotate to a page with free space, acquiring from global heap if needed.
    alaska::SizedPage *rotate_sized_page(int cls);

    // Allocate a slot of `bytes` (ImmixPage::slot_size) for `m` from the
    // ImmixPage heap. Returns the object header.
    inline alaska::ObjectHeader *immix_alloc(size_t bytes, alaska::Mapping &m);
    // Make the hole fit `bytes`: find the next hole, or switch the active page.
    void immix_refill(size_t bytes);
    // Free the object at `ptr` in `page`, which this thread owns.
    inline void immix_free_local(alaska::ImmixPage *page, void *ptr);
    // Put `page` (not active) on immix_recycle or immix_full by its free lines.
    void immix_file(alaska::ImmixPage *page);
  };




  class LockedThreadCache final {
   public:
    LockedThreadCache(ThreadCache &tc)
        : tc(tc) {
      // tc.lock.lock();
    }


    ~LockedThreadCache(void) {
      // tc.lock.unlock();
    }

    // Delete copy constructor and copy assignment operator
    LockedThreadCache(const LockedThreadCache &) = delete;
    LockedThreadCache &operator=(const LockedThreadCache &) = delete;

    // Delete move constructor and move assignment operator
    LockedThreadCache(LockedThreadCache &&) = delete;
    LockedThreadCache &operator=(LockedThreadCache &&) = delete;

    ThreadCache &operator*(void) { return tc; }
    ThreadCache *operator->(void) { return &tc; }

   private:
    ThreadCache &tc;
  };


  // Free-function allocation interface. Defined alongside ThreadCache methods in
  // ThreadCache.cpp so the compiler can inline the TC lookup and dispatch together.
  void *halloc(size_t size) noexcept;
  void *hcalloc(size_t nmemb, size_t size) noexcept;
  void *hrealloc(void *handle, size_t new_size) noexcept;
  void hfree(void *handle) noexcept;
  size_t halloc_usable_size(void *handle) noexcept;
  // `align` must be a power of two. Alignments above min_object_align give a raw
  // pointer from the huge allocator, not a handle.
  void *halloc_aligned(size_t align, size_t size) noexcept;

  // Pointer-returning allocation interface (no handles).
  void *stub_malloc(size_t size) noexcept;
  void *stub_calloc(size_t nmemb, size_t size) noexcept;
  void *stub_realloc(void *ptr, size_t new_size) noexcept;
  void stub_free(void *ptr) noexcept;
  size_t stub_malloc_usable_size(void *ptr) noexcept;
  void *stub_malloc_aligned(size_t align, size_t size) noexcept;

  // The alignment that every halloc and stub_malloc result has. An object slot
  // is a multiple of 16 bytes plus an 8-byte ObjectHeader, so only 8 is certain.
  static constexpr size_t min_object_align = 8;









  inline alaska::ObjectHeader *ThreadCache::immix_alloc(size_t bytes, alaska::Mapping &m) {
    if (unlikely(bytes > (size_t)(immix_hole.limit - immix_hole.cursor))) immix_refill(bytes);

    char *slot = immix_hole.cursor;
    immix_hole.cursor = slot + bytes;
    immix_active->add_object(slot, bytes);

    auto *header = (alaska::ObjectHeader *)slot;
    header->reset(m, bytes - sizeof(alaska::ObjectHeader));
    return header;
  }


  inline void ThreadCache::immix_free_local(alaska::ImmixPage *page, void *ptr) {
    page->release_object(ptr);
    // A full page goes back to the recycle list when it has enough free lines.
    // The page state comes first: it changes less often than the free lines.
    if (unlikely(!page->is_active() && !page->is_recyclable() &&
                 page->free_lines() >= alaska::immix_config.recycle_lines)) {
      immix_file(page);
    }
  }


  inline alaska::Mapping *ThreadCache::new_mapping(void) {
    // Slab is guarenteed to be non-null, because it is allocated in the constructor of
    // ThreadCache.
    auto *slab = this->current_slab;

    auto &htfl = slab->get_freelist();

    auto *m = TC_ALIGNED(htfl.peek());

    if (m != nullptr) {
      htfl.pop_unchecked(m);
      return (alaska::Mapping *)m;
    }
    return new_mapping_generic();
  }

}  // namespace alaska
