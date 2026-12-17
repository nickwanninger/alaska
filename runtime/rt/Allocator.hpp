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

#include <alaska/alloc/Allocator.hpp>
#include <alaska/alloc/SizedPageHeap.hpp>
#include <alaska/alloc/SlabHandles.hpp>
#include <alaska/alloc/SystemHeap.hpp>
#include <alaska/alloc/ThreadCache.hpp>

namespace alaska {

  // The policies of the compiler runtime. Change them here to build the runtime with another
  // allocator design.
  using RuntimeCache =
      alloc::ThreadCache<alloc::SlabHandles, alloc::SizedPageHeap, alloc::ThreadOwner>;
  using RuntimeAllocator = alloc::Allocator<RuntimeCache, alloc::SystemHeap>;

}  // namespace alaska
