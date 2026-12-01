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
#include <alaska/kbe/Strategy.hpp>
#include <alaska/handles/ObjectHeader.hpp>
#include <ck/lock.h>
#include <ck/ring.h>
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

      if (klen == 8 && !strncmp(p, "strategy", 8)) {
        if (vlen == 0 || vlen >= sizeof(strategy)) {
          snprintf(err, errlen, "strategy '%.*s' is empty or too long", (int)vlen, val);
          return false;
        }
        memcpy(strategy, val, vlen);
        strategy[vlen] = '\0';
      } else if (klen == 9 && !strncmp(p, "budget_kb", 9)) {
        if (!parse_u64(val, vlen, &budget_kb)) {
          snprintf(err, errlen, "budget_kb '%.*s' is not a number", (int)vlen, val);
          return false;
        }
      } else if (klen == 7 && !strncmp(p, "measure", 7)) {
        if (vlen != 1 || (val[0] != '0' && val[0] != '1')) {
          snprintf(err, errlen, "measure '%.*s' must be 0 or 1", (int)vlen, val);
          return false;
        }
        measure = val[0] == '1';
      } else {
        snprintf(err, errlen, "unknown key '%.*s' (strategy, budget_kb, measure)", (int)klen, p);
        return false;
      }
      p += len;
      if (*p == ',') p++;
    }
    return true;
  }


  void Service::print_stats(FILE *out) {
    Stats s = stats();
    fprintf(out,
            "ALASKA_KBE strategy=%s budget_kb=%lu faults=%lu fault_handles=%lu fault_bytes=%lu "
            "spurious_faults=%lu moves=%lu alloc_fills=%lu alloc_fill_handles=%lu evictions=%lu "
            "evicted_handles=%lu evicted_bytes=%lu resident_peak=%lu resident_bytes_peak=%lu "
            "measure=%d prefetch_handles=%lu prefetch_bytes=%lu used_handles=%lu used_bytes=%lu "
            "unused_handles=%lu unused_bytes=%lu\n",
            strategy_name(), m_config.budget_kb, s.faults, s.fault_handles, s.fault_bytes,
            s.spurious_faults, s.moves, s.alloc_fills, s.alloc_fill_handles, s.evictions,
            s.evicted_handles, s.evicted_bytes, s.resident_peak, s.resident_bytes_peak,
            m_config.measure ? 1 : 0, s.prefetch_handles, s.prefetch_bytes, s.used_handles,
            s.used_bytes, s.unused_handles, s.unused_bytes);
  }


  static uint64_t object_size(uint64_t hid) {
    return alaska::ObjectHeader::from(alaska::Mapping::from_handle_id(hid))->object_size();
  }


  // The service for one strategy S (see Strategy.hpp for its members). One
  // lock covers all state; the strategy is called with it held.
  template <typename S>
  class ServiceImpl final : public Service {
   public:
    // The strategy is made in place from `args` (a CohortTable cannot move).
    template <typename... Args>
    explicit ServiceImpl(const Config &config, Args... args)
        : Service(config)
        , m_strategy(args...)
        , m_budget_bytes(config.budget_kb * 1024)
        , m_fifo(CohortTable::max_cohorts) {
      m_resident = map<uint8_t>(CohortTable::max_cohorts);
      m_cohort_bytes = map<uint64_t>(CohortTable::max_cohorts);
    }

    ~ServiceImpl() override {
      munmap(m_resident, CohortTable::max_cohorts * sizeof(uint8_t));
      munmap(m_cohort_bytes, CohortTable::max_cohorts * sizeof(uint64_t));
    }

    void on_alloc(alaska::Mapping *m) override {
      uint64_t hid = m->handle_id();
      void *object = m->get_pointer();
      uint64_t size = alaska::ObjectHeader::from(object)->object_size();

      ck::scoped_lock l(m_lock);
      uint32_t cid = m_strategy.on_alloc(hid, object, size);
      if (m_resident[cid]) {
        add_bytes(cid, size);
      } else {
        m_trigger = hid;
        uint64_t handles = make_resident(cid);
        m_stats.alloc_fills++;
        m_stats.alloc_fill_handles += handles;
      }
      fit_budget(cid);
    }

    void on_free(alaska::Mapping *m) override {
      uint64_t hid = m->handle_id();
      ck::scoped_lock l(m_lock);
      uint32_t cid = m_strategy.cohort_of(hid);
      if (cid != CohortTable::none && m_resident[cid]) sub_bytes(cid, object_size(hid));
      if (m_config.measure && HTE_IS_TRACED(m->get_raw_value())) {
        // Freed while on probation: prefetched, but never used.
        m_stats.unused_handles++;
        m_stats.unused_bytes += object_size(hid);
      }
      m_strategy.on_free(hid);
    }

    void on_fault(alaska::Mapping *m) override {
      uint64_t hid = m->handle_id();
      ck::scoped_lock l(m_lock);
      if (m_config.measure && first_use(m, hid)) return;
      m_stats.faults++;
      uint32_t cid = m_strategy.cohort_of(hid);
      if (cid == CohortTable::none || m_resident[cid]) {
        // Not from an eviction (for example ALASKA_CTL_MARK_FOR_FAULT): let the access go on.
        m->try_set_invalid(false);
        m_stats.spurious_faults++;
        return;
      }
      // The strategy can regroup first, so the cohort that comes back is its
      // new cohort. The fault counts each handle that it made valid.
      m_trigger = hid;
      uint64_t handles = m_valid_handles, bytes = m_valid_bytes;
      m_strategy.on_fault(hid, *this);
      cid = m_strategy.cohort_of(hid);
      if (!m_resident[cid]) make_resident(cid);
      m_stats.fault_handles += m_valid_handles - handles;
      m_stats.fault_bytes += m_valid_bytes - bytes;
      fit_budget(cid);
    }

    Stats stats(void) override {
      ck::scoped_lock l(m_lock);
      return m_stats;
    }

    uint64_t resident_cohorts(void) override {
      ck::scoped_lock l(m_lock);
      return m_nresident;
    }

    uint64_t resident_bytes(void) override {
      ck::scoped_lock l(m_lock);
      return m_resident_bytes;
    }

    uint32_t cohort_of(alaska::Mapping *m) override {
      ck::scoped_lock l(m_lock);
      return m_strategy.cohort_of(m->handle_id());
    }

    bool is_resident(alaska::Mapping *m) override {
      ck::scoped_lock l(m_lock);
      return m_resident[m_strategy.cohort_of(m->handle_id())] != 0;
    }

    const char *strategy_name(void) const override { return m_strategy.name(); }

    // For the strategy (the lock is held).
    bool is_resident(uint32_t cid) const { return m_resident[cid] != 0; }

    // Move `hid` to cohort `cid`. The HTE of `hid` gets the residency of `cid`.
    // A valid handle that moves to a resident cohort keeps its HTE (and its
    // probation); an invalid one becomes valid, as a prefetch unless it is the
    // trigger.
    void move(uint64_t hid, uint32_t cid) {
      uint32_t old = m_strategy.cohort_of(hid);
      if (old == cid) return;
      uint64_t size = object_size(hid);
      if (old != CohortTable::none && m_resident[old]) sub_bytes(old, size);
      m_strategy.reassign(hid, cid);
      m_stats.moves++;
      if (m_resident[cid]) {
        add_bytes(cid, size);
        validate(hid, size);
        return;
      }
      uint64_t prev;
      if (alaska::Mapping::from_handle_id(hid)->try_update_bits(HTE_MASK_PENDING, HTE_MASK_TRACED, &prev) &&
          (prev & HTE_MASK_TRACED)) {
        m_stats.unused_handles++;
        m_stats.unused_bytes += size;
      }
    }

    // Make the new, empty cohort `cid` resident, so moves into it keep handles valid.
    void open(uint32_t cid) {
      if (!m_resident[cid]) make_resident(cid);
    }

   private:
    template <typename T>
    static T *map(uint64_t n) {
      void *p = mmap(nullptr, n * sizeof(T), PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
      if (p == MAP_FAILED) {
        perror("alaska kbe: mmap");
        abort();
      }
      return (T *)p;
    }

    // A translation of a handle on probation (traced, not invalid): count its
    // first use and let the access go on. Returns false if `m` is not on probation.
    bool first_use(alaska::Mapping *m, uint64_t hid) {
      uint64_t v = m->get_raw_value();
      if (!HTE_IS_TRACED(v) || HTE_IS_PENDING(v)) return false;
      if (m->try_update_bits(0, HTE_MASK_TRACED)) {
        m_stats.used_handles++;
        m_stats.used_bytes += object_size(hid);
        m_trigger = hid;
        m_strategy.on_touch(hid, *this);
      }
      return true;
    }

    void note_peak(void) {
      if (m_nresident > m_stats.resident_peak) m_stats.resident_peak = m_nresident;
      if (m_resident_bytes > m_stats.resident_bytes_peak)
        m_stats.resident_bytes_peak = m_resident_bytes;
    }

    void add_bytes(uint32_t cid, uint64_t size) {
      m_cohort_bytes[cid] += size;
      m_resident_bytes += size;
      note_peak();
    }

    void sub_bytes(uint32_t cid, uint64_t size) {
      // Saturate: the bytes of a resident cohort come from a walk of its
      // members, and another thread can add a member before its on_alloc.
      size = size < m_cohort_bytes[cid] ? size : m_cohort_bytes[cid];
      m_cohort_bytes[cid] -= size;
      m_resident_bytes -= size;
    }

    // Make `hid` valid if it is invalid. With measure=1, a handle other than
    // m_trigger (the fault or allocation in progress) goes on probation (the
    // traced bit): a prefetch. Returns true if the handle became valid.
    bool validate(uint64_t hid, uint64_t size) {
      auto *m = alaska::Mapping::from_handle_id(hid);
      if (!HTE_IS_PENDING(m->get_raw_value())) return false;
      bool probation = m_config.measure && hid != m_trigger;
      uint64_t old;
      if (!m->try_update_bits(probation ? HTE_MASK_TRACED : 0,
                              HTE_MASK_PENDING | (probation ? 0 : HTE_MASK_TRACED), &old) ||
          !(old & HTE_MASK_PENDING))
        return false;
      m_valid_handles++;
      m_valid_bytes += size;
      if (probation) {
        m_stats.prefetch_handles++;
        m_stats.prefetch_bytes += size;
      }
      return true;
    }

    // Make `cid` resident (it is not). Returns the handles that became valid.
    uint64_t make_resident(uint32_t cid) {
      uint64_t handles = 0, bytes = 0;
      m_strategy.for_each_handle_in_cohort(cid, [&](uint64_t hid) {
        uint64_t size = object_size(hid);
        bytes += size;
        handles += validate(hid, size);
      });
      m_resident[cid] = 1;
      m_nresident++;
      m_cohort_bytes[cid] = bytes;
      m_resident_bytes += bytes;
      m_fifo.push(cid);
      note_peak();
      return handles;
    }

    void evict(uint32_t cid) {
      uint64_t handles = 0;
      m_strategy.for_each_handle_in_cohort(cid, [&](uint64_t hid) {
        uint64_t old;
        if (!alaska::Mapping::from_handle_id(hid)->try_update_bits(HTE_MASK_PENDING, HTE_MASK_TRACED, &old))
          return;
        if (!(old & HTE_MASK_PENDING)) handles++;
        if (old & HTE_MASK_TRACED) {
          // Still on probation: prefetched, but never used.
          m_stats.unused_handles++;
          m_stats.unused_bytes += object_size(hid);
        }
      });
      m_resident[cid] = 0;
      m_nresident--;
      m_resident_bytes -= m_cohort_bytes[cid];
      m_stats.evictions++;
      m_stats.evicted_handles += handles;
      m_stats.evicted_bytes += m_cohort_bytes[cid];
      m_cohort_bytes[cid] = 0;
    }

    // Evict the oldest cohorts, but not `keep`, until the resident bytes fit the budget.
    void fit_budget(uint32_t keep) {
      if (m_budget_bytes == 0) return;
      // Each resident cohort is in the FIFO once, so one pass looks at each at most once.
      size_t n = m_fifo.size();
      while (m_resident_bytes > m_budget_bytes && n-- > 0) {
        uint32_t victim = m_fifo.pop();
        if (victim == keep) {
          m_fifo.push(victim);
          continue;
        }
        evict(victim);
      }
    }

    S m_strategy;
    uint64_t m_budget_bytes;
    ck::mutex m_lock;
    Stats m_stats;
    uint8_t *m_resident = nullptr;     // per cohort: resident or not
    uint64_t *m_cohort_bytes = nullptr;  // per resident cohort: object bytes
    uint64_t m_nresident = 0;
    uint64_t m_resident_bytes = 0;
    uint64_t m_trigger = 0;  // the handle of the fault or allocation in progress
    uint64_t m_valid_handles = 0, m_valid_bytes = 0;  // made valid, for the fault counts
    ck::ring<uint32_t> m_fifo;  // the resident cohorts, oldest first
  };


  Service *try_create(const char *spec, const HeapInfo &heap, char *err, size_t errlen) {
    Config config;
    if (!config.parse(spec, err, errlen)) return nullptr;

    // The strategy spec is "name:N" or "name:N:M".
    const char *s = config.strategy;
    const char *colon = strchr(s, ':');
    uint64_t n = 0, m = 0;
    bool has_m = false;
    if (colon) {
      const char *second = strchr(colon + 1, ':');
      size_t nlen = second ? (size_t)(second - colon - 1) : strlen(colon + 1);
      if (!parse_u64(colon + 1, nlen, &n)) n = 0;
      if (second) {
        has_m = true;
        if (!parse_u64(second + 1, strlen(second + 1), &m) || m == 0) n = 0;
      }
    }
    if (!colon || n == 0) {
      snprintf(err, errlen, "strategy '%s' needs numbers > 0: name:N or name:N:M", s);
      return nullptr;
    }
    size_t len = colon - s;
    auto is = [&](const char *name) { return strlen(name) == len && !strncmp(s, name, len); };
    bool pow2 = (n & (n - 1)) == 0;
    if (has_m && !is("gen")) {
      snprintf(err, errlen, "strategy '%s' takes one number", s);
      return nullptr;
    }

    if (is("hid")) {
      if (!pow2 || n > alaska::HandleTable::slab_capacity) {
        snprintf(err, errlen, "hid:%lu must be a power of two from 1 to %zu", n,
                 alaska::HandleTable::slab_capacity);
        return nullptr;
      }
      return new ServiceImpl<HidStrategy>(config, n);
    }
    if (is("page")) {
      if (!pow2 || n < 16) {
        snprintf(err, errlen, "page:%lu must be a power of two >= 16", n);
        return nullptr;
      }
      return new ServiceImpl<PageStrategy>(config, n, heap.heap_base);
    }
    if (is("epoch")) return new ServiceImpl<EpochStrategy>(config, n);
    if (is("cofault")) return new ServiceImpl<CofaultStrategy>(config, n);
    if (is("bfs")) return new ServiceImpl<ReachStrategy<false, false>>(config, n);
    if (is("dfs")) return new ServiceImpl<ReachStrategy<true, false>>(config, n);
    if (is("bfs-all")) return new ServiceImpl<ReachStrategy<false, true>>(config, n);
    if (is("dfs-all")) return new ServiceImpl<ReachStrategy<true, true>>(config, n);
    if (is("gen")) return new ServiceImpl<GenStrategy>(config, n, has_m ? m : 65536);
    if (is("sizeclass")) return new ServiceImpl<SizeClassStrategy>(config, n);
    if (is("site")) return new ServiceImpl<SiteStrategy>(config, n);
    if (is("edge")) {
      if (!config.measure) {
        snprintf(err, errlen, "edge:%lu learns from first touches: it needs measure=1", n);
        return nullptr;
      }
      return new ServiceImpl<EdgeStrategy>(config, n);
    }
    snprintf(err, errlen, "unknown strategy '%.*s' (hid, page, epoch, cofault, bfs, dfs, bfs-all, dfs-all, gen, "
             "sizeclass, site, edge)",
             (int)len, s);
    return nullptr;
  }


  Service *create(const char *spec, const HeapInfo &heap) {
    char err[160];
    Service *service = try_create(spec, heap, err, sizeof(err));
    if (service == nullptr) {
      fprintf(stderr, "ALASKA_KBE='%s': %s\n", spec, err);
      abort();
    }
    return service;
  }

}  // namespace alaska::kbe
