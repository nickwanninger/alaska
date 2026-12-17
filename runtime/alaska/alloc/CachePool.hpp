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

#include <ck/new.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/mman.h>

namespace alaska::alloc {

  // Gives each thread one cache of type `Cache`. A thread gets a cache on its first call to
  // `current`. At thread exit, the cache goes to an idle list, and the next new thread adopts
  // it with all its slabs, pages and live objects. The pool never unmaps a cache, so a cache
  // address names one cache for the life of the process. The pool is hidden, so each shared
  // object that instantiates it has its own caches.
  template <class Cache>
  class __attribute__((visibility("hidden"))) CachePool {
   public:
    // The calling thread's cache.
    static Cache &current() {
      if (local) [[likely]] {
        return local->cache;
      }
      return attach();
    }


   private:
    struct Node {
      Cache cache;
      Node *nextIdle = nullptr;
    };

    __attribute__((tls_model("initial-exec"))) static inline thread_local Node *local = nullptr;

    static inline pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static inline Node *idle = nullptr;
    static inline pthread_once_t keyOnce = PTHREAD_ONCE_INIT;
    static inline pthread_key_t exitKey;


    [[gnu::noinline]] static Cache &attach() {
      pthread_once(&keyOnce, [] {
        pthread_key_create(&exitKey, detach);
      });

      pthread_mutex_lock(&lock);
      Node *node = idle;
      if (node) {
        idle = node->nextIdle;
      }
      pthread_mutex_unlock(&lock);

      // TODO: What should a thread do when mmap fails here? Today it aborts.
      if (!node) {
        void *memory =
            mmap(nullptr, sizeof(Node), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (memory == MAP_FAILED) {
          abort();
        }
        node = new (memory) Node();
      }

      // The key value must be non-null for pthread to call `detach` at thread exit.
      local = node;
      pthread_setspecific(exitKey, node);
      return node->cache;
    }


    // Runs at thread exit. A later destructor that allocates or frees attaches a cache again,
    // and pthread then calls `detach` again.
    static void detach(void *value) {
      auto *node = static_cast<Node *>(value);
      local = nullptr;

      pthread_mutex_lock(&lock);
      node->nextIdle = idle;
      idle = node;
      pthread_mutex_unlock(&lock);
    }
  };

}  // namespace alaska::alloc
