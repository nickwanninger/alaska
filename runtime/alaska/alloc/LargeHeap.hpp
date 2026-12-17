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

#include <alaska/util/utils.h>
#include <dlfcn.h>
#include <malloc.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

// glibc's allocator under its internal names. A library that replaces malloc uses them for
// pointers that glibc allocated.
extern "C" void __libc_free(void *pointer);
extern "C" void *__libc_realloc(void *pointer, size_t size);

namespace alaska::alloc {

  //=========================
  // Page runs
  //=========================

  // Objects that the thread cache does not hold come from runs of 4 KB pages in one reserved
  // range, so ownership is an address check. A run's first page holds a header in front of
  // the object. A freed run gives its memory back except the first page and waits on a free
  // list for reuse. One lock protects the free lists: these sizes are rare.
  namespace runs {
    // An object of `size` bytes aligned to `alignment` (a power of two). Returns null and sets
    // errno to ENOMEM when the range is full or `size` is too large.
    void *allocate(size_t alignment, size_t size);

    // An allocation whose bytes read zero.
    void *allocateZeroed(size_t size);

    // Free an object that `owns` accepts.
    void release(void *data);

    // The usable size of an object that `owns` accepts.
    size_t usableSize(void *data);

    // True if `pointer` is inside the run range.
    bool owns(const void *pointer);
  }  // namespace runs



  //=========================
  // Foreign pointers
  //=========================

  // Pointers that this runtime did not allocate. In the compiler runtime they come from libc
  // (for example strdup), whose malloc is not replaced.
  struct SystemForeign {
    static void free(void *pointer) { ::free(pointer); }

    static void *realloc(void *pointer, size_t size) { return ::realloc(pointer, size); }

    static size_t usableSize(void *pointer) { return ::malloc_usable_size(pointer); }
  };


  // Foreign pointers in a library that replaces malloc: glibc allocated them before the
  // replacement took over. glibc exports its allocator under __libc_* names, except the usable
  // size, which comes from the next definition after this library.
  struct LibcForeign {
    static void free(void *pointer) { __libc_free(pointer); }

    static void *realloc(void *pointer, size_t size) { return __libc_realloc(pointer, size); }

    // The lookup has no guard: two threads that race both store the same pointer. A guarded
    // static would need the C++ runtime, which a library that replaces malloc cannot assume.
    static size_t usableSize(void *pointer) {
      using UsableSize = size_t (*)(void *);
      static UsableSize next = nullptr;

      UsableSize function = __atomic_load_n(&next, __ATOMIC_RELAXED);
      if (!function) {
        function = reinterpret_cast<UsableSize>(dlsym(RTLD_NEXT, "malloc_usable_size"));
        __atomic_store_n(&next, function, __ATOMIC_RELAXED);
      }
      return function ? function(pointer) : 0;
    }
  };



  //=========================
  // Large object policy
  //=========================

  // A policy for objects that the thread cache does not hold. It returns raw pointers from page
  // runs. Pointers that it does not own go to `Foreign`.
  template <class Foreign>
  struct LargeHeap {
    static void *alloc(size_t size) { return runs::allocate(16, size); }

    static void *allocAligned(size_t alignment, size_t size) {
      return runs::allocate(alignment, size);
    }

    static void *calloc(size_t bytes) { return runs::allocateZeroed(bytes); }

    static void free(void *pointer) {
      if (!pointer) {
        return;
      }
      if (runs::owns(pointer)) {
        runs::release(pointer);
        return;
      }
      Foreign::free(pointer);
    }

    static size_t usableSize(void *pointer) {
      if (!pointer) {
        return 0;
      }
      if (runs::owns(pointer)) {
        return runs::usableSize(pointer);
      }
      return Foreign::usableSize(pointer);
    }

    // True if this policy can resize `pointer` itself. A foreign pointer can also become a
    // handle, so the caller decides.
    static bool owns(void *pointer) { return runs::owns(pointer); }

    static void *reallocForeign(void *pointer, size_t size) {
      return Foreign::realloc(pointer, size);
    }
  };

}  // namespace alaska::alloc
