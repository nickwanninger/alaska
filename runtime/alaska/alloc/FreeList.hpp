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

#include <alaska/alaska.hpp>
#include <stdint.h>

namespace alaska::alloc {

  // A handle table entry. A live entry holds the alaska::Mapping that translation reads. A free
  // entry links to the next free entry of the same slab, which alaska::Mapping::is_free reads as
  // free.
  union MappingSlot {
    alaska::Mapping mapping;
    MappingSlot *next;

    // The entry of a handle. The handle must be a base handle from this allocator.
    static MappingSlot *from(void *handle) {
      return reinterpret_cast<MappingSlot *>(alaska::Mapping::from_handle(handle));
    }
  };

  static_assert(sizeof(MappingSlot) == sizeof(alaska::Mapping));


  // The 8-byte header before each object slot. A live slot holds its mapping, so a free can
  // find the handle from the object address. A free slot links to the next free slot.
  union Slot {
    MappingSlot *owner;
    Slot *next;
  };

  static_assert(sizeof(Slot) == 8);


  // Push `item` onto a list that other threads also push onto. Only the owner of the list
  // detaches it, with an acquire exchange.
  template <class Item>
  void publishRemote(Item *&returned, Item *item) {
    auto *head = __atomic_load_n(&returned, __ATOMIC_RELAXED);
    do {
      item->next = head;
      // Publish the link before the owner can detach this item.
      __atomic_thread_fence(__ATOMIC_RELEASE);
    } while (!__atomic_compare_exchange_n(&returned, &head, item, true, __ATOMIC_RELAXED,
                                          __ATOMIC_RELAXED));
  }


  // The free lists of one region. The owner pops and pushes `available` without atomics.
  // Other threads push onto `returned`. Memory from `cursor` to the region end was never handed
  // out, and `supply` carves it into items on demand.
  template <class Item>
  struct FreeList {
    Item *available;
    Item *returned;
    uintptr_t cursor;
    // The owner token of the per-thread state that owns this region. It never changes after
    // the owner reserves the region.
    uint64_t owner;

    // True if the per-thread state with `token` owns this region.
    bool ownedBy(uint64_t token) const {
      return __atomic_load_n(&owner, __ATOMIC_RELAXED) == token;
    }

    // Return an item from another thread. Any thread can call this.
    void pushRemote(Item *item) { publishRemote(returned, item); }

    // Refill `available` when it is empty: first from the returned items, then with up to 64
    // fresh items of `stride` bytes that end before `end`. Only the owner calls this. Returns
    // false if the region has no free item.
    bool supply(uintptr_t end, uintptr_t stride) {
      if (!available) {
        available = __atomic_exchange_n(&returned, nullptr, __ATOMIC_ACQUIRE);
      }

      if (!available) {
        for (unsigned n = 0; n < 64 && cursor <= end - stride; n++) {
          auto *item = reinterpret_cast<Item *>(cursor);
          item->next = available;
          available = item;
          cursor += stride;
        }
      }

      return available != nullptr;
    }

    // Pop one item from `available`. Only the owner calls this. Returns null if it is empty.
    ALASKA_INLINE Item *take() {
      auto *item = available;
      if (item) {
        available = item->next;
      }
      return item;
    }

    // Push one item onto `available`. Only the owner calls this.
    ALASKA_INLINE void put(Item *item) {
      item->next = available;
      available = item;
    }
  };

}  // namespace alaska::alloc
