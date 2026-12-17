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
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

namespace alaska::alloc {

  // An owner policy for caches that are not bound to threads, for example in tests.
  struct Unowned {
    template <class Cache>
    static void attach(Cache &) {}
  };


  // An owner policy that gives each thread one cache in static TLS. A new thread's cache is
  // zero, so its first allocation misses every fast path and reaches `attach` from the slow
  // path. The fast paths have no check for a missing cache.
  //
  // At thread exit, the cache state moves to an idle list. The next thread that attaches takes
  // it over with all its slabs, pages and live objects. The handle and object policies decide
  // ownership by their `active` pointers, not by the address of the cache, so a copy of the
  // state is a complete transfer.
  //
  // The cache must be safe to copy with memcpy and must be zero when it holds no state.
  struct __attribute__((visibility("hidden"))) ThreadOwner {
    // The calling thread's cache.
    template <class Cache>
    ALASKA_INLINE static Cache &local() {
      return Storage<Cache>::cache;
    }


    // Called by the cache's slow path before it reserves storage. On the first call in a
    // thread, take over an idle cache state and register the thread exit hook.
    template <class Cache>
    static void attach(Cache &cache) {
      if (Storage<Cache>::attached) [[likely]] {
        return;
      }
      Storage<Cache>::attachThread(cache);
    }


   private:
    template <class Cache>
    struct Storage {
      struct Node {
        alignas(Cache) unsigned char state[sizeof(Cache)];
        Node *next;
      };

      __attribute__((tls_model("initial-exec"))) static inline constinit thread_local Cache cache{};
      __attribute__((tls_model("initial-exec"))) static inline thread_local bool attached = false;

      static inline pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
      // Nodes that hold the state of an exited thread's cache.
      static inline Node *idle = nullptr;
      // Nodes with no state, for reuse.
      static inline Node *spare = nullptr;
      static inline pthread_once_t keyOnce = PTHREAD_ONCE_INIT;
      static inline pthread_key_t exitKey;


      [[gnu::noinline]] static void attachThread(Cache &cache) {
        attached = true;
        pthread_once(&keyOnce, [] {
          pthread_key_create(&exitKey, detach);
        });
        // The key value must be non-null for pthread to call `detach` at thread exit.
        pthread_setspecific(exitKey, &cache);

        pthread_mutex_lock(&lock);
        if (Node *node = idle) {
          idle = node->next;
          memcpy(static_cast<void *>(&cache), node->state, sizeof(Cache));
          node->next = spare;
          spare = node;
        }
        pthread_mutex_unlock(&lock);
      }


      // Runs at thread exit with the exiting thread's cache. A later destructor that
      // allocates attaches again, and pthread then calls `detach` again.
      static void detach(void *value) {
        auto *cache = static_cast<Cache *>(value);

        pthread_mutex_lock(&lock);
        Node *node = spare;
        if (node) {
          spare = node->next;
        } else {
          // TODO: What should a thread do when mmap fails here? Today it aborts.
          void *memory = mmap(nullptr, sizeof(Node), PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
          if (memory == MAP_FAILED) {
            abort();
          }
          node = static_cast<Node *>(memory);
        }
        memcpy(node->state, static_cast<void *>(cache), sizeof(Cache));
        node->next = idle;
        idle = node;
        pthread_mutex_unlock(&lock);

        memset(static_cast<void *>(cache), 0, sizeof(Cache));
        attached = false;
      }
    };
  };

}  // namespace alaska::alloc
