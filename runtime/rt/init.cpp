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


// This file contains the initialization and deinitialization functions for the
// alaska::Runtime instance, as well as some other bookkeeping logic.

#include <alaska/core/Runtime.hpp>
#include <alaska/alaska.hpp>
#include <rt/barrier.hpp>
#include <pthread.h>
#include <stdio.h>
#include <ck/queue.h>
#include <alaska/util/RateCounter.hpp>
#include "alaska/heaps/HeapPage.hpp"

static alaska::Runtime *the_runtime = nullptr;


struct CompilerRuntimeBarrierManager : public alaska::BarrierManager {
  ~CompilerRuntimeBarrierManager() override = default;
  bool begin(void) override { return alaska::barrier::begin(); }
  void end(void) override { alaska::barrier::end(); }
};

static CompilerRuntimeBarrierManager the_barrier_manager;

static pthread_t barrier_thread;
static void *barrier_thread_func(void *) {
  bool in_marking_state = true;


  // FILE *log = fopen("heaps.csv", "w");
  // fprintf(log, "timestamp,heapid,last_use_ms\n");

  auto boot_time = alaska::now_ms();

  float toWait = 0.125;  // Seconds to wait before the first barrier.
  int iteration = 0;

#ifdef ALASKA_FAULT_LOG
  FILE *log = fopen("faults.csv", "w");
  printf("Logging to faults.csv\n");
  fprintf(log,
          "timestamp,total_objects,total_waiting_faults,total_bytes,bytes_waiting,pct_faults\n");
#endif

  while (1) {
    auto &rt = alaska::Runtime::get();
    useconds_t sleep_time = (useconds_t)(toWait * 1000000);
    usleep(sleep_time);

    continue;

    uint64_t old_heaps = 0;
    uint64_t total_heaps = 0;
    uint64_t young_heaps = 0;
    auto start = alaska_timestamp();

    rt.with_barrier([&]() {
      auto now = alaska::now_ms();
      auto timestamp = now - boot_time;

      int i = 0;
      uintptr_t heap_start = (uintptr_t)rt.heap.base_pointer();
      auto old_cutoff = now - (sleep_time / 2) / 1000;

      rt.heap.for_each_page([&](alaska::HeapPage *page) {
        uintptr_t page_addr = (uintptr_t)page->start();
        uintptr_t page_index = (page_addr - heap_start) / alaska::page_size;
        total_heaps++;
        if (page->time_of_last_use > old_cutoff) {
          young_heaps++;
        }
      });

      iteration += 1;
      bool is_marking = false;
      if (iteration == 15) {
        is_marking = true;
        iteration = 0;
      }

      uint64_t total_faults_waiting = 0;
      uint64_t total_objects = 0;

      uint64_t hfps = rt.handle_faults.digest();
      float mhfps = hfps / 1e6;


      uint64_t total_faults_waiting_bytes = 0;
      uint64_t total_objects_bytes = 0;
      rt.heap.for_each_page([&](alaska::HeapPage *page) {
        for (auto *obj : page->objects()) {
          if (!obj->is_active()) continue;
          total_objects++;
          size_t size = obj->real_object_size();
          total_objects_bytes += size;
          auto *mapping = obj->get_mapping();
          if (mapping->fault_pending()) {
            total_faults_waiting++;
            total_faults_waiting_bytes += size;
          }
        }
      });


      float pct_waiting =
          total_objects > 0 ? (total_faults_waiting * 100.0f) / total_objects : 0.0f;
      alaska::printf(
          "Objects waiting for fault resolution: %zu/%zu (%.2f%%) %10f MHF/S\n",
          total_faults_waiting, total_objects, pct_waiting, mhfps);
      // fprintf(log, "%lu,%lu,%lu,%lu,%lu,%.2f\n", timestamp, total_objects, total_faults_waiting,
      //         total_objects_bytes, total_faults_waiting_bytes, pct_waiting);
#ifdef ALASKA_FAULT_LOG
      fflush(log);
#endif




      // auto *swap = rt.get_swap_space();
      // if (swap) {
      //   FILE* debug = fopen("swap_debug.txt", "w");
      //   swap->debug_dump(debug);
      //   fclose(debug);
      //   for (auto *page : rt.heap.get_aging_pages()) {
      //     if (page->time_of_last_use > old_cutoff) break;

      //     old_heaps++;
      //     rt.heap.promote_to_elderly(*page);

      //     // now that that page is old, we should mark all the objects in it as
      //     // invalid (so we fault on it!)
      //     for (auto *obj : page->objects()) {
      //       if (!obj->is_active()) continue;

      //       // Temporary thrashing protection
      //       if (obj->localized) continue;

      //       auto *mapping = obj->get_mapping();
      //       if (mapping->is_pinned()) continue;

      //       swap->swap_out(mapping);
      //     }
      //   }
      // }



      for (auto *page : rt.heap.get_aging_pages()) {
        if (page->time_of_last_use > old_cutoff) break;

        old_heaps++;
        rt.heap.promote_to_elderly(*page);

        // now that that page is old, we should mark all the objects in it as
        // invalid (so we fault on it!)
        for (auto *obj : page->objects()) {
          if (!obj->is_active()) continue;

          // Temporary thrashing protection
          if (obj->localized) continue;

          auto *mapping = obj->get_mapping();
          if (mapping->is_pinned()) continue;

          obj->localized = true;
          obj->get_mapping()->set_fault_pending(true);
          obj->get_mapping()->set_access_traced(true);
        }
      }

      // fflush(log);
    });


    auto end = alaska_timestamp();
    auto duration_ns = end - start;
    // alaska::printf("Barrier took %10.2fms o:%lu y:%lu t:%lu\n", duration_ns / 1e6, old_heaps,
    //                young_heaps, total_heaps);
  }

  return NULL;
}


#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

static pthread_t cmd_thread;
static void *cmd_thread_function(void *arg) {
  int port = (int)(intptr_t)arg;
  int sockfd;
  struct sockaddr_in servaddr, cliaddr;

  if ((sockfd = socket(AF_INET, SOCK_DGRAM, 0)) < 0) {
    perror("socket creation failed");
    return NULL;
  }

  memset(&servaddr, 0, sizeof(servaddr));
  memset(&cliaddr, 0, sizeof(cliaddr));

  servaddr.sin_family = AF_INET;
  servaddr.sin_addr.s_addr = inet_addr("127.0.0.1");
  servaddr.sin_port = htons(port);

  if (bind(sockfd, (const struct sockaddr *)&servaddr, sizeof(servaddr)) < 0) {
    perror("bind failed");
    return NULL;
  }
  printf("Alaska Runtime listening on 127.0.0.1:%d\n", port);

  char buffer[1024];
  while (true) {
    socklen_t len = sizeof(cliaddr);
    int n = recvfrom(sockfd, (char *)buffer, 1024, MSG_WAITALL, (struct sockaddr *)&cliaddr, &len);
    if (n < 0) {
      perror("recvfrom");
      continue;
    }

    while (n > 0 && (buffer[n - 1] == '\n' || buffer[n - 1] == '\r')) {
      n--;
    }

    buffer[n] = '\0';
    // hexdump the buffer
    for (int i = 0; i < n; i++) {
      printf("%02x ", buffer[i]);
    }
    printf("\n");

    // printf("Client : %s\n", buffer);
    //
    if (strcmp(buffer, "dump") == 0) {
      auto &rt = alaska::Runtime::get();
      bool ran = rt.with_barrier([&]() {
        auto &ht = rt.handle_table;
        FILE *out = fopen("dump.bin", "wb");
        ht.for_each_handle([&](alaska::Mapping *h) {
          uint64_t hid = h->handle_id();
          auto header = alaska::ObjectHeader::from(h);
          uint64_t size = header->object_size();
          fwrite(&hid, sizeof(hid), 1, out);
          fwrite(&size, sizeof(size), 1, out);
          fwrite(header->data(), size, 1, out);
        });
        fclose(out);
        return;
      });

      if (ran) {
        const char *response = "success\n";
        sendto(sockfd, response, strlen(response), MSG_CONFIRM, (const struct sockaddr *)&cliaddr,
               len);
      } else {
        const char *response = "failed\n";
        sendto(sockfd, response, strlen(response), MSG_CONFIRM, (const struct sockaddr *)&cliaddr,
               len);
      }
      continue;
    }

    if (strcmp(buffer, "tc") == 0) {
      auto &rt = alaska::Runtime::get();
      char *out_buf = nullptr;
      size_t out_size = 0;
      FILE *mem = open_memstream(&out_buf, &out_size);

      rt.tcs_lock.lock();
      for (auto *tc : rt.tcs) {
        tc->dump_info(mem);
      }
      rt.tcs_lock.unlock();

      fflush(mem);
      fclose(mem);

      sendto(sockfd, out_buf, out_size, MSG_CONFIRM, (const struct sockaddr *)&cliaddr, len);
      free(out_buf);
    } else if (strcmp(buffer, "ping") == 0) {
      const char *response = "pong";
      sendto(sockfd, response, strlen(response), MSG_CONFIRM, (const struct sockaddr *)&cliaddr,
             len);
    } else {
      printf("Unknown command: %s\n", buffer);
    }
  }

  return NULL;
}


#include <fcntl.h>
#include <sys/mman.h>
#include <alaska/dwarf/dwarf_parser.h>


// Handle fault emulation statistics, from the process that made the runtime.
static pid_t kbe_pid = 0;
static void kbe_exit(void) {
  if (getpid() != kbe_pid) return;
  const char *path = getenv("ALASKA_KBE_STATS");
  FILE *out = path ? fopen(path, "w") : stderr;
  if (out == nullptr) {
    perror("ALASKA_KBE_STATS");
    return;
  }
  the_runtime->kbe->print_stats(out);
  if (out != stderr) fclose(out);
}


void __attribute__((constructor(102))) alaska_init(void) {
  alaska::Configuration config;
  config.swap_enabled = true;
  config.swap_path = "alaska.swap";

  // Allocate the runtime simply by creating a new instance of it. Everywhere
  // we use it, we will use alaska::Runtime::get() to get the singleton instance.
  the_runtime = new alaska::Runtime(config);
  // Attach the runtime's barrier manager
  the_runtime->barrier_manager = &the_barrier_manager;
  if (the_runtime->kbe != nullptr) {
    kbe_pid = getpid();
    atexit(kbe_exit);
  }
  // Trigger the current() bootstrap swap now so the hot path skips init checks.
  alaska::ThreadCache::current();
  if (getenv("ALASKA_NO_BARRIER_THREAD") == nullptr) {
    pthread_create(&barrier_thread, NULL, barrier_thread_func, NULL);
  }

  char *port_env = getenv("ALASKA_CMD_PORT");
  if (port_env) {
    int port = atoi(port_env);
    pthread_create(&cmd_thread, NULL, cmd_thread_function, (void *)(intptr_t)port);
  }
}

void __attribute__((destructor)) alaska_deinit(void) {}
