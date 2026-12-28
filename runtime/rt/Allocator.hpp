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
#include <alaska/alloc/LargeHeap.hpp>
#include <alaska/alloc/PackedPageHeap.hpp>
#include <alaska/alloc/SizedPageHeap.hpp>
#include <alaska/alloc/SlabHandles.hpp>
#include <alaska/alloc/ThreadCache.hpp>
#include <alaska/vm/VmHandleMode.hpp>

namespace alaska {

  // The policies of the runtimes: the compiler runtime (libalaska) and the Yukon libraries.
  // Change them here to build the runtimes with another allocator design. The CMake option
  // ALASKA_PAGE_LAYOUT selects the page layout.
#if defined(ALASKA_PAGE_LAYOUT_PACKED)
  using RuntimeObjects = alloc::PackedPageHeap;
#else
  using RuntimeObjects = alloc::SizedPageHeap;
#endif

  using RuntimeCache = alloc::ThreadCache<alloc::SlabHandles, RuntimeObjects, alloc::ThreadOwner>;

  // The handle mode of the runtimes. With ALASKA_VM, allocation goes through the Svalbard VM
  // (alaska/vm/Vm.hpp), which is off until its environment variable sets a budget.
#if ALASKA_VM
  template <class Cache>
  using RuntimeHandleMode = vm::VmHandleMode<Cache>;
#else
  template <class Cache>
  using RuntimeHandleMode = alloc::HandleMode<Cache>;
#endif

  // The compiler runtime does not replace malloc, so foreign pointers go to libc's free.
  using RuntimeAllocator =
      alloc::Allocator<RuntimeCache, alloc::LargeHeap<alloc::SystemForeign>, RuntimeHandleMode>;

}  // namespace alaska
