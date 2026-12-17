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

#include <malloc.h>
#include <stdlib.h>

namespace alaska::alloc {

  // A policy for objects that the thread cache does not hold. It returns raw pointers from the
  // system allocator. The runtime itself is not compiled by Alaska, so these calls reach libc.
  // Frees of other pointers that are not handles, for example from strdup in libc, also come
  // here.
  struct SystemHeap {
    static void *alloc(size_t size) { return ::malloc(size); }

    static void *calloc(size_t count, size_t size) { return ::calloc(count, size); }

    static void *realloc(void *pointer, size_t size) { return ::realloc(pointer, size); }

    static void free(void *pointer) { ::free(pointer); }

    static size_t usableSize(void *pointer) { return ::malloc_usable_size(pointer); }
  };

}  // namespace alaska::alloc
