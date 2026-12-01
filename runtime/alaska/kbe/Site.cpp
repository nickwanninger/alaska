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
#include <alaska/kbe/Strategy.hpp>
#include <execinfo.h>
#include <link.h>

namespace alaska::kbe {

  // The executable segment of the object (libalaska or the program) that
  // holds this file's code. Frames in it are the runtime's own.
  static uintptr_t runtime_lo = 0, runtime_hi = 0;

  static int find_runtime(struct dl_phdr_info *info, size_t, void *) {
    uintptr_t marker = (uintptr_t)&allocation_site;
    for (int i = 0; i < info->dlpi_phnum; i++) {
      const ElfW(Phdr) &ph = info->dlpi_phdr[i];
      if (ph.p_type != PT_LOAD || !(ph.p_flags & PF_X)) continue;
      uintptr_t lo = info->dlpi_addr + ph.p_vaddr;
      uintptr_t hi = lo + ph.p_memsz;
      if (marker >= lo && marker < hi) {
        runtime_lo = lo;
        runtime_hi = hi;
        return 1;
      }
    }
    return 0;
  }


  uint64_t allocation_site(int depth) {
    if (runtime_hi == 0) dl_iterate_phdr(find_runtime, nullptr);
    void *frames[32];
    int n = backtrace(frames, 32);
    uint64_t hash = 0xcbf29ce484222325UL;  // FNV-1a over the return addresses
    int used = 0;
    for (int i = 0; i < n && used < depth; i++) {
      uintptr_t pc = (uintptr_t)frames[i];
      if (pc >= runtime_lo && pc < runtime_hi) continue;
      for (int b = 0; b < 8; b++) {
        hash ^= (pc >> (8 * b)) & 0xff;
        hash *= 0x100000001b3UL;
      }
      used++;
    }
    return hash;
  }

}  // namespace alaska::kbe
