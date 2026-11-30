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
#include <alaska/kbe/Service.hpp>
#include <alaska/handles/HandleTable.hpp>
#include <alaska/handles/ObjectHeader.hpp>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

namespace alaska::kbe {

  static bool parse_u64(const char *s, size_t len, uint64_t *out) {
    if (len == 0) return false;
    uint64_t v = 0;
    for (size_t i = 0; i < len; i++) {
      if (s[i] < '0' || s[i] > '9') return false;
      v = v * 10 + (s[i] - '0');
    }
    *out = v;
    return true;
  }


  bool Config::parse(const char *spec, char *err, size_t errlen) {
    const char *p = spec;
    while (*p) {
      const char *end = strchr(p, ',');
      size_t len = end ? (size_t)(end - p) : strlen(p);
      const char *eq = (const char *)memchr(p, '=', len);
      if (eq == nullptr) {
        snprintf(err, errlen, "'%.*s' is not key=value", (int)len, p);
        return false;
      }
      size_t klen = eq - p;
      const char *val = eq + 1;
      size_t vlen = len - klen - 1;
      uint64_t v;
      if (!parse_u64(val, vlen, &v)) {
        snprintf(err, errlen, "'%.*s' is not a number", (int)vlen, val);
        return false;
      }

      if (klen == 5 && !strncmp(p, "group", 5)) {
        if (v == 0 || (v & (v - 1)) != 0 || v > HandleTable::slab_capacity) {
          snprintf(err, errlen, "group=%lu must be a power of two from 1 to %zu", v,
                   HandleTable::slab_capacity);
          return false;
        }
        group_hids = v;
      } else if (klen == 6 && !strncmp(p, "budget", 6)) {
        budget = v;
      } else {
        snprintf(err, errlen, "unknown key '%.*s'", (int)klen, p);
        return false;
      }
      p += len;
      if (*p == ',') p++;
    }
    return true;
  }


  Service *create(const char *spec) {
    Config config;
    char err[128];
    if (!config.parse(spec, err, sizeof(err))) {
      fprintf(stderr, "ALASKA_KBE='%s': %s\n", spec, err);
      abort();
    }
    return new Service(config);
  }


  static void *map_zeroed(size_t bytes) {
    void *p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
                   -1, 0);
    if (p == MAP_FAILED) {
      perror("alaska kbe: mmap");
      abort();
    }
    return p;
  }


  Service::Service(const Config &config)
      : m_config(config) {
    m_ngroups = HandleTable::handle_count / m_config.group_hids + 1;
    m_resident = (uint8_t *)map_zeroed(m_ngroups);
    if (m_config.budget > 0) m_fifo = (uint64_t *)map_zeroed(m_config.budget * sizeof(uint64_t));
  }


  Service::~Service() {
    munmap(m_resident, m_ngroups);
    if (m_fifo) munmap(m_fifo, m_config.budget * sizeof(uint64_t));
  }


  uint64_t Service::group_of(alaska::Mapping *m) const {
    return (uint64_t)m->handle_id() / m_config.group_hids;
  }


  uint64_t Service::set_group_invalid(uint64_t gid, bool invalid, uint64_t *bytes) {
    // A group is inside one slab, and a slab is mapped if any of its handles exists.
    auto *first = alaska::Mapping::from_handle_id(gid * m_config.group_hids);
    uint64_t changed = 0;
    for (uint64_t i = 0; i < m_config.group_hids; i++) {
      auto *m = first + i;
      // The first entry of a slab holds the slab pointer, not an object.
      if ((uintptr_t)m % HandleTable::slab_size == 0) continue;
      void *ptr;
      if (m->try_set_invalid(invalid, &ptr)) {
        changed++;
        if (bytes) *bytes += alaska::ObjectHeader::from(ptr)->object_size();
      }
    }
    return changed;
  }


  bool Service::make_resident(uint64_t gid, uint64_t *handles, uint64_t *bytes) {
    *handles = set_group_invalid(gid, false, bytes);
    if (m_resident[gid]) return false;

    m_resident[gid] = 1;
    if (m_config.budget == 0) return true;

    if (m_fifo_count == m_config.budget) {
      uint64_t victim = m_fifo[m_fifo_head];
      m_fifo_head = (m_fifo_head + 1) % m_config.budget;
      m_fifo_count--;
      m_resident[victim] = 0;
      m_stats.evictions++;
      m_stats.evicted_handles += set_group_invalid(victim, true, nullptr);
    }
    m_fifo[(m_fifo_head + m_fifo_count) % m_config.budget] = gid;
    m_fifo_count++;
    if (m_fifo_count > m_stats.resident_peak) m_stats.resident_peak = m_fifo_count;
    return true;
  }


  void Service::on_alloc(alaska::Mapping *m) {
    ck::scoped_lock l(m_lock);
    uint64_t handles = 0, bytes = 0;
    if (make_resident(group_of(m), &handles, &bytes)) {
      m_stats.alloc_fills++;
      m_stats.alloc_fill_handles += handles;
    }
  }


  void Service::on_fault(alaska::Mapping *m) {
    ck::scoped_lock l(m_lock);
    uint64_t handles = 0, bytes = 0;
    m_stats.faults++;
    if (!make_resident(group_of(m), &handles, &bytes)) m_stats.spurious_faults++;
    m_stats.fault_handles += handles;
    m_stats.fault_bytes += bytes;
  }


  Stats Service::stats(void) {
    ck::scoped_lock l(m_lock);
    return m_stats;
  }


  uint64_t Service::resident_groups(void) {
    ck::scoped_lock l(m_lock);
    return m_config.budget ? m_fifo_count : 0;
  }


  bool Service::is_resident(alaska::Mapping *m) {
    ck::scoped_lock l(m_lock);
    return m_resident[group_of(m)] != 0;
  }


  void Service::print_stats(FILE *out) {
    Stats s = stats();
    fprintf(out,
            "ALASKA_KBE group=%lu budget=%lu faults=%lu fault_handles=%lu fault_bytes=%lu "
            "spurious_faults=%lu alloc_fills=%lu alloc_fill_handles=%lu evictions=%lu "
            "evicted_handles=%lu resident_peak=%lu\n",
            m_config.group_hids, m_config.budget, s.faults, s.fault_handles, s.fault_bytes,
            s.spurious_faults, s.alloc_fills, s.alloc_fill_handles, s.evictions,
            s.evicted_handles, s.resident_peak);
  }

}  // namespace alaska::kbe
