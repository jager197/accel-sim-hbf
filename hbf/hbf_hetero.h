// HBF v0.7.0: HBM-HBF Heterogeneous Memory Coordination Layer (HeteroMemMgr)
//
// Couples a parameterized HBM3e/HBM4 pseudo-channel timing model with the
// standalone OCP-faithful event-driven HBF kernel (libhbf::HbfDevice) on a
// unified nanosecond timeline.
//
// Directly supports comparing the three canonical GPU-HBF access paradigms
// and two physical packaging topologies:
//   Access Paradigms:
//     1. FLAT_PEER      : Unified physical addressing across HBM and HBF pools
//                         (configurable Weights-in-HBF / KV-in-HBM / KV-in-HBF placement).
//     2. TIERED_CACHE   : HBM acts as a managed cache/paging tier for HBF
//                         (configurable block size, LRU/LFU eviction, Eager/Lazy writeback).
//     3. ASYNC_PREFETCH : Software/GPU-driven async DMA migration & layer prefetch into HBM
//                         staging buffer, overlapping HBF reads with active compute and
//                         optional interference-aware HBM scheduling.
//   Packaging Topologies:
//     - BESIDE   : HBM and HBF co-packaged beside GPU on independent interposer interfaces.
//     - CASCADED : HBF daisy-chained behind HBM Base Die; HBF traffic traverses HBM relay
//                  interface (adds hop delay + contends with HBM channel bandwidth).

#ifndef HBF_HETERO_H
#define HBF_HETERO_H

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <list>
#include <queue>
#include <unordered_map>
#include <vector>

#include "libhbf.h"

namespace libhbf {

enum class AccessParadigm : uint8_t {
  FLAT_PEER = 0,       // Paradigm 1: Direct unified HBM + HBF addressing
  TIERED_CACHE = 1,    // Paradigm 2: HBM as hardware/VM cache/paging tier over HBF
  ASYNC_PREFETCH = 2   // Paradigm 3: Software/DMA async prefetch & migration into HBM
};

enum class PackagingTopology : uint8_t {
  BESIDE = 0,          // Peer stacks beside GPU (independent HBM & HBF ports)
  CASCADED = 1         // HBF cascaded behind HBM Base Die (shared GPU-HBM interface)
};

enum class CacheReplPolicy : uint8_t { LRU = 0, LFU = 1 };
enum class WritePolicy : uint8_t { LAZY_WRITEBACK = 0, EAGER_WRITETHROUGH = 1 };

enum class TensorRegion : uint8_t {
  DENSE_WEIGHTS = 0,
  EXPERT_WEIGHTS = 1,
  KV_CACHE = 2,
  ACTIVATION = 3
};

struct HbmConfig {
  uint32_t num_stacks = 4;               // e.g., 4 stacks in 4:2 HBM:HBF
  uint32_t pseudo_channels_per_stack = 16;
  double bw_gbps_per_stack = 1200.0;     // HBM3e ~1.2 TB/s/stack (4 stacks = 4.8 TB/s)
  double t_read_ns = 90.0;               // Unloaded HBM read latency
  double t_write_ns = 95.0;              // Unloaded HBM write latency
  double row_miss_penalty_ns = 18.0;     // DRAM row activation + precharge overhead
  double rw_turnaround_ns = 12.0;        // Bus R<->W turnaround penalty
  double energy_pj_per_bit = 3.5;        // HBM3e access energy
  // Cascaded topology relay parameters (HBF traffic through HBM base die)
  double cascade_hop_ns = 25.0;          // Base-die relay latency per hop
  double cascade_relay_bw_gbps = 1600.0; // Aggregate HBM-HBF D2D relay link bandwidth
};

struct HeteroConfig {
  AccessParadigm paradigm = AccessParadigm::FLAT_PEER;
  PackagingTopology topology = PackagingTopology::BESIDE;
  HbmConfig hbm;
  DeviceConfig hbf;

  // Flat/Peer placement flags (which logical regions map directly to HBF)
  bool place_dense_in_hbf = false;
  bool place_experts_in_hbf = true;
  bool place_kv_in_hbf = false;

  // Tiered Cache parameters
  uint32_t cache_block_bytes = 4096;     // Cache/paging granularity (4 KiB .. 2 MiB)
  uint64_t cache_capacity_blocks = 16384; // Default 64 MiB logical cache window for fast tests
  CacheReplPolicy repl_policy = CacheReplPolicy::LRU;
  WritePolicy write_policy = WritePolicy::LAZY_WRITEBACK;

  // Async Prefetch / Migration parameters
  uint64_t prefetch_buffer_blocks = 16384;
  bool interference_aware_hbm_sched = true;  // Deprioritize migration writes behind SM demand reads
};

struct HeteroRequest {
  uint64_t req_id = 0;
  uint64_t addr = 0;
  uint32_t bytes = 4096;
  OpType op = OpType::READ;
  TensorRegion region = TensorRegion::EXPERT_WEIGHTS;
  double arrival_ns = 0.0;
  uint64_t user_tag = 0;
};

struct HeteroCompletion {
  uint64_t req_id = 0;
  uint64_t addr = 0;
  uint32_t bytes = 0;
  OpType op = OpType::READ;
  TensorRegion region = TensorRegion::EXPERT_WEIGHTS;
  bool served_from_hbm = false;
  bool prefetch_hit = false;
  bool prefetch_inflight_hit = false;
  double arrival_ns = 0.0;
  double complete_ns = 0.0;
  uint64_t user_tag = 0;
};

using HeteroCallback = std::function<void(const HeteroCompletion &)>;

struct HeteroStats {
  uint64_t demand_reads = 0;
  uint64_t demand_writes = 0;
  uint64_t demand_read_bytes = 0;
  uint64_t demand_write_bytes = 0;
  uint64_t hbm_hits = 0;
  uint64_t hbf_misses = 0;
  uint64_t prefetch_issued = 0;
  uint64_t prefetch_hits = 0;
  uint64_t prefetch_inflight_hits = 0;
  uint64_t cache_evictions = 0;
  uint64_t dirty_writebacks = 0;
  uint64_t hbm_rw_turnarounds = 0;
  uint64_t hbm_row_misses = 0;
  double hbm_energy_j = 0.0;
  double total_cascade_wait_ns = 0.0;

  double makespan_ns = 0.0;
  double eff_demand_bw_gbps = 0.0;
  double mean_read_lat_ns = 0.0;
  double p50_read_lat_ns = 0.0;
  double p95_read_lat_ns = 0.0;
  double p99_read_lat_ns = 0.0;
  double mean_write_lat_ns = 0.0;
  double p99_write_lat_ns = 0.0;
  double hbm_hit_rate = 0.0;

  DeviceStats hbf;
};

// ============================================================================
// Parameterized HBM3e/HBM4 Pseudo-Channel Timing Model
// ============================================================================
class HbmSubSystem {
 public:
  explicit HbmSubSystem(const HbmConfig &cfg = HbmConfig()) : m_cfg(cfg) { reset(cfg); }

  void reset(const HbmConfig &cfg) {
    m_cfg = cfg;
    uint32_t total_pc = std::max(1u, cfg.num_stacks * std::max(1u, cfg.pseudo_channels_per_stack));
    m_pc.assign(total_pc, PcState{});
    double total_bw_gbps = std::max(1.0, (double)cfg.num_stacks * cfg.bw_gbps_per_stack);
    m_bw_per_pc_bpns = total_bw_gbps / (double)total_pc;  // GB/s == B/ns
    m_relay_free_ns = 0.0;
    m_relay_bpns = std::max(1.0, cfg.cascade_relay_bw_gbps);
    n_rw_turnarounds = 0;
    n_row_misses = 0;
    total_energy_nj = 0.0;
    total_cascade_wait_ns = 0.0;
  }

  // Reserve an HBM pseudo-channel for a read or write; returns completion time (ns).
  // When `is_bg_migration` is true and `interference_aware` is enabled, migration writes
  // batch row accesses and incur reduced turnaround disruption against SM reads.
  double access(uint64_t addr, uint32_t bytes, bool is_write, double arrival_ns,
                bool is_bg_migration = false, bool interference_aware = false) {
    uint32_t pc_id = (uint32_t)((addr / 4096ull) % m_pc.size());
    uint64_t row_id = addr >> 16;  // 64 KiB DRAM row granularity
    PcState &pc = m_pc[pc_id];

    double start = std::max(arrival_ns, pc.free_ns);
    double extra = 0.0;

    if (pc.initialized && pc.last_is_write != is_write) {
      if (!(is_bg_migration && interference_aware)) {
        extra += m_cfg.rw_turnaround_ns;
        n_rw_turnarounds++;
      } else {
        // Interference-aware scheduling batches migration writes into idle windows
        extra += m_cfg.rw_turnaround_ns * 0.25;
      }
    }
    if (!pc.initialized || pc.open_row != row_id) {
      if (!(is_bg_migration && interference_aware)) {
        extra += m_cfg.row_miss_penalty_ns;
        n_row_misses++;
      } else {
        extra += m_cfg.row_miss_penalty_ns * 0.4;
      }
      pc.open_row = row_id;
    }

    double xfer_ns = (double)bytes / m_bw_per_pc_bpns;
    pc.free_ns = start + extra + xfer_ns;
    pc.last_is_write = is_write;
    pc.initialized = true;

    double base_lat = is_write ? m_cfg.t_write_ns : m_cfg.t_read_ns;
    total_energy_nj += (double)bytes * 8.0 * m_cfg.energy_pj_per_bit * 1e-3;
    return pc.free_ns + base_lat;
  }

  // Reserve shared HBM-HBF Base-Die relay link in CASCADED topology (adds hop + contention).
  double reserve_cascade_relay(uint64_t addr, uint32_t bytes, bool is_write, double arrival_ns) {
    double s = std::max(arrival_ns, m_relay_free_ns);
    double wait = s - arrival_ns;
    total_cascade_wait_ns += wait;
    double xfer = (double)bytes / m_relay_bpns;
    m_relay_free_ns = s + xfer;
    // Also contends on the corresponding HBM channel interface in cascaded packaging
    double hbm_port_done = access(addr, bytes, is_write, s, true, false) -
                           (is_write ? m_cfg.t_write_ns : m_cfg.t_read_ns);
    return std::max(m_relay_free_ns, hbm_port_done) + m_cfg.cascade_hop_ns;
  }

  uint64_t n_rw_turnarounds = 0;
  uint64_t n_row_misses = 0;
  double total_energy_nj = 0.0;
  double total_cascade_wait_ns = 0.0;

 private:
  struct PcState {
    double free_ns = 0.0;
    uint64_t open_row = 0;
    bool last_is_write = false;
    bool initialized = false;
  };
  HbmConfig m_cfg;
  std::vector<PcState> m_pc;
  double m_bw_per_pc_bpns = 75.0;
  double m_relay_free_ns = 0.0;
  double m_relay_bpns = 1600.0;
};

// ============================================================================
// Unified HBM-HBF Heterogeneous Memory Manager (HeteroMemMgr)
// ============================================================================
class HeteroMemMgr {
 public:
  explicit HeteroMemMgr(const HeteroConfig &cfg = HeteroConfig())
      : m_cfg(cfg), m_hbm(cfg.hbm), m_hbf(cfg.hbf) {
    reset(cfg);
  }

  void reset(const HeteroConfig &cfg) {
    m_cfg = cfg;
    m_hbm.reset(cfg.hbm);
    m_hbf.reset(cfg.hbf);
    m_next_req_id = 0;
    m_demand_reads = m_demand_writes = 0;
    m_demand_read_bytes = m_demand_write_bytes = 0;
    m_hbm_hits = m_hbf_misses = 0;
    m_prefetch_issued = m_prefetch_hits = m_prefetch_inflight_hits = 0;
    m_cache_evictions = m_dirty_writebacks = 0;
    m_first_arrival_ns = 1e30;
    m_last_complete_ns = 0.0;
    m_read_lats.clear();
    m_write_lats.clear();
    m_lru_list.clear();
    m_cache_map.clear();
    m_prefetch_ready_ns.clear();
    m_prefetch_lru.clear();
    m_prefetch_lru_pos.clear();
    m_deferred_cbs.clear();
  }

  const HeteroConfig &config() const { return m_cfg; }
  HbfDevice &hbf() { return m_hbf; }
  const HbfDevice &hbf() const { return m_hbf; }

  // Software/GPU-driven Async Prefetch / Migration (Paradigm 3: ASYNC_PREFETCH).
  // Migrates `bytes` (split into 4 KiB HBF pages) starting at `addr` from HBF into HBM
  // starting at `issue_ns`, recording the exact ready timestamp in HBM.
  void issue_prefetch(uint64_t addr, uint32_t bytes, double issue_ns) {
    uint32_t blk_sz = std::max(4096u, m_cfg.cache_block_bytes);
    uint64_t b0 = addr / blk_sz;
    uint64_t b1 = (addr + bytes + blk_sz - 1) / blk_sz;
    for (uint64_t blk = b0; blk < b1; ++blk) {
      // Already staged or in-flight in prefetch buffer
      auto pit = m_prefetch_ready_ns.find(blk);
      if (pit != m_prefetch_ready_ns.end()) {
        touch_prefetch_lru(blk);
        continue;
      }
      m_prefetch_issued++;
      // Evict oldest staged block if buffer full
      if (m_prefetch_lru.size() >= m_cfg.prefetch_buffer_blocks && !m_prefetch_lru.empty()) {
        uint64_t victim = m_prefetch_lru.back();
        m_prefetch_lru.pop_back();
        m_prefetch_lru_pos.erase(victim);
        m_prefetch_ready_ns.erase(victim);
      }
      // Mark placeholder as in-flight (infinity until HBF read returns)
      m_prefetch_ready_ns[blk] = std::numeric_limits<double>::infinity();
      m_prefetch_lru.push_front(blk);
      m_prefetch_lru_pos[blk] = m_prefetch_lru.begin();

      // Advance HBF up to issue_ns so timestamps stay causal
      double hbf_issue = issue_ns;
      if (m_cfg.topology == PackagingTopology::CASCADED) {
        hbf_issue += m_cfg.hbm.cascade_hop_ns;
      }
      uint64_t page_addr = blk * blk_sz;
      Request r;
      r.addr = page_addr;
      r.bytes = std::min<uint32_t>(blk_sz, m_cfg.hbf.page_bytes);
      r.op = OpType::READ;
      r.arrival_ns = hbf_issue;
      m_hbf.submit(r, [this, blk, page_addr, blk_sz](const Completion &c) {
        double arrived_hbm = c.complete_ns;
        if (m_cfg.topology == PackagingTopology::CASCADED) {
          arrived_hbm = m_hbm.reserve_cascade_relay(page_addr, blk_sz, true, arrived_hbm);
        }
        // Write migrated expert/weight block into HBM staging buffer
        double hbm_ready = m_hbm.access(
            page_addr, blk_sz, true, arrived_hbm,
            /*is_bg_migration=*/true,
            /*interference_aware=*/m_cfg.interference_aware_hbm_sched);
        m_prefetch_ready_ns[blk] = hbm_ready;
        // Release any demand reads that arrived while this prefetch was in flight
        auto wit = m_prefetch_waiters.find(blk);
        if (wit != m_prefetch_waiters.end()) {
          for (auto &w : wit->second) {
            double start_hbm = std::max(w.req.arrival_ns, hbm_ready);
            double done = m_hbm.access(w.req.addr, w.req.bytes, false, start_hbm);
            complete_demand(w.req, w.cb, true, false, true, done);
          }
          m_prefetch_waiters.erase(wit);
        }
      });
    }
  }

  // Submit a demand read or write request to the heterogeneous memory hierarchy.
  uint64_t submit(HeteroRequest req, HeteroCallback cb = nullptr) {
    if (req.req_id == 0) req.req_id = ++m_next_req_id;
    if (req.arrival_ns < m_first_arrival_ns) m_first_arrival_ns = req.arrival_ns;

    // Advance underlying HBF engine up to arrival_ns so prefetch/cache completions
    // prior to arrival_ns are visible immediately.
    if (req.arrival_ns > m_hbf.now_ns()) {
      m_hbf.run_until(req.arrival_ns);
    }

    switch (m_cfg.paradigm) {
      case AccessParadigm::FLAT_PEER:
        handle_flat_peer(req, std::move(cb));
        break;
      case AccessParadigm::TIERED_CACHE:
        handle_tiered_cache(req, std::move(cb));
        break;
      case AccessParadigm::ASYNC_PREFETCH:
        handle_async_prefetch(req, std::move(cb));
        break;
    }
    return req.req_id;
  }

  // Drain all pending HBF/HBM operations and compute final stats.
  void finish() {
    m_hbf.run_all();
  }

  HeteroStats stats() const {
    HeteroStats s = {};
    s.demand_reads = m_demand_reads;
    s.demand_writes = m_demand_writes;
    s.demand_read_bytes = m_demand_read_bytes;
    s.demand_write_bytes = m_demand_write_bytes;
    s.hbm_hits = m_hbm_hits;
    s.hbf_misses = m_hbf_misses;
    s.prefetch_issued = m_prefetch_issued;
    s.prefetch_hits = m_prefetch_hits;
    s.prefetch_inflight_hits = m_prefetch_inflight_hits;
    s.cache_evictions = m_cache_evictions;
    s.dirty_writebacks = m_dirty_writebacks;
    s.hbm_rw_turnarounds = m_hbm.n_rw_turnarounds;
    s.hbm_row_misses = m_hbm.n_row_misses;
    s.hbm_energy_j = m_hbm.total_energy_nj * 1e-9;
    s.total_cascade_wait_ns = m_hbm.total_cascade_wait_ns;
    s.hbf = m_hbf.stats();

    if (m_last_complete_ns > m_first_arrival_ns) {
      s.makespan_ns = m_last_complete_ns - m_first_arrival_ns;
      double total_bytes = (double)(m_demand_read_bytes + m_demand_write_bytes);
      s.eff_demand_bw_gbps = total_bytes / s.makespan_ns;  // B/ns == GB/s
    }
    uint64_t total_ops = m_hbm_hits + m_hbf_misses;
    s.hbm_hit_rate = total_ops > 0 ? (double)m_hbm_hits / (double)total_ops : 0.0;

    if (!m_read_lats.empty()) {
      auto r = m_read_lats;
      std::sort(r.begin(), r.end());
      double sum = 0.0;
      for (double v : r) sum += v;
      s.mean_read_lat_ns = sum / (double)r.size();
      s.p50_read_lat_ns = pct(r, 0.50);
      s.p95_read_lat_ns = pct(r, 0.95);
      s.p99_read_lat_ns = pct(r, 0.99);
    }
    if (!m_write_lats.empty()) {
      auto w = m_write_lats;
      std::sort(w.begin(), w.end());
      double sum = 0.0;
      for (double v : w) sum += v;
      s.mean_write_lat_ns = sum / (double)w.size();
      s.p99_write_lat_ns = pct(w, 0.99);
    }
    return s;
  }

 private:
  struct CacheEntry {
    uint64_t block_id = 0;
    bool dirty = false;
    uint64_t freq = 1;
    std::list<uint64_t>::iterator lru_it;
  };

  struct PendingWaiter {
    HeteroRequest req;
    HeteroCallback cb;
  };

  static double pct(const std::vector<double> &sorted, double p) {
    if (sorted.empty()) return 0.0;
    size_t idx = (size_t)std::floor(p * (double)(sorted.size() - 1));
    if (idx >= sorted.size()) idx = sorted.size() - 1;
    return sorted[idx];
  }

  bool region_mapped_to_hbf(TensorRegion reg) const {
    switch (reg) {
      case TensorRegion::DENSE_WEIGHTS:  return m_cfg.place_dense_in_hbf;
      case TensorRegion::EXPERT_WEIGHTS: return m_cfg.place_experts_in_hbf;
      case TensorRegion::KV_CACHE:       return m_cfg.place_kv_in_hbf;
      case TensorRegion::ACTIVATION:     return false;
    }
    return false;
  }

  void complete_demand(const HeteroRequest &req, const HeteroCallback &cb,
                       bool served_hbm, bool pf_hit, bool pf_inflight, double complete_ns) {
    double lat = std::max(0.0, complete_ns - req.arrival_ns);
    if (complete_ns > m_last_complete_ns) m_last_complete_ns = complete_ns;
    if (req.op == OpType::READ) {
      m_demand_reads++;
      m_demand_read_bytes += req.bytes;
      m_read_lats.push_back(lat);
    } else {
      m_demand_writes++;
      m_demand_write_bytes += req.bytes;
      m_write_lats.push_back(lat);
    }
    if (cb) {
      HeteroCompletion c = {};
      c.req_id = req.req_id;
      c.addr = req.addr;
      c.bytes = req.bytes;
      c.op = req.op;
      c.region = req.region;
      c.served_from_hbm = served_hbm;
      c.prefetch_hit = pf_hit;
      c.prefetch_inflight_hit = pf_inflight;
      c.arrival_ns = req.arrival_ns;
      c.complete_ns = complete_ns;
      c.user_tag = req.user_tag;
      cb(c);
    }
  }

  // Paradigm 1: Flat / Peer Direct Addressing
  void handle_flat_peer(const HeteroRequest &req, HeteroCallback cb) {
    if (!region_mapped_to_hbf(req.region)) {
      m_hbm_hits++;
      double done = m_hbm.access(req.addr, req.bytes, req.op == OpType::WRITE, req.arrival_ns);
      complete_demand(req, cb, true, false, false, done);
      return;
    }
    m_hbf_misses++;
    double hbf_arr = req.arrival_ns;
    if (m_cfg.topology == PackagingTopology::CASCADED) {
      hbf_arr = m_hbm.reserve_cascade_relay(req.addr, req.op == OpType::WRITE ? req.bytes : 64,
                                            req.op == OpType::WRITE, req.arrival_ns);
    }
    Request hr;
    hr.addr = req.addr;
    hr.bytes = req.bytes;
    hr.op = req.op;
    hr.arrival_ns = hbf_arr;
    m_hbf.submit(hr, [this, req, cb](const Completion &c) {
      double done = c.complete_ns;
      if (m_cfg.topology == PackagingTopology::CASCADED && req.op == OpType::READ) {
        done = m_hbm.reserve_cascade_relay(req.addr, req.bytes, false, done);
      }
      complete_demand(req, cb, false, false, false, done);
    });
  }

  // Paradigm 2: HBM as Tiered Cache / Paging Layer over HBF
  void touch_cache_entry(CacheEntry &e) {
    e.freq++;
    m_lru_list.erase(e.lru_it);
    m_lru_list.push_front(e.block_id);
    e.lru_it = m_lru_list.begin();
  }

  void insert_cache_block(uint64_t blk, bool dirty, double now_ns) {
    auto it = m_cache_map.find(blk);
    if (it != m_cache_map.end()) {
      if (dirty) it->second.dirty = true;
      touch_cache_entry(it->second);
      return;
    }
    if (m_cache_map.size() >= m_cfg.cache_capacity_blocks && !m_lru_list.empty()) {
      uint64_t victim_blk = m_lru_list.back();
      if (m_cfg.repl_policy == CacheReplPolicy::LFU) {
        // Sample last 8 LRU candidates for O(1) decayed-LFU victim selection
        uint64_t min_f = ~0ull;
        auto rit = m_lru_list.rbegin();
        for (int k = 0; k < 8 && rit != m_lru_list.rend(); ++k, ++rit) {
          uint64_t cand = *rit;
          auto cit = m_cache_map.find(cand);
          if (cit != m_cache_map.end() && cit->second.freq < min_f) {
            min_f = cit->second.freq;
            victim_blk = cand;
          }
        }
      }
      auto vit = m_cache_map.find(victim_blk);
      bool victim_dirty = (vit != m_cache_map.end() && vit->second.dirty);
      if (vit != m_cache_map.end()) {
        m_lru_list.erase(vit->second.lru_it);
        m_cache_map.erase(vit);
      }
      m_cache_evictions++;
      if (victim_dirty && m_cfg.write_policy == WritePolicy::LAZY_WRITEBACK) {
        m_dirty_writebacks++;
        uint32_t blk_sz = std::max(4096u, m_cfg.cache_block_bytes);
        Request wb;
        wb.addr = victim_blk * blk_sz;
        wb.bytes = std::min<uint32_t>(blk_sz, m_cfg.hbf.page_bytes);
        wb.op = OpType::WRITE;
        wb.arrival_ns = now_ns;
        m_hbf.submit(wb, nullptr);
      }
    }
    m_lru_list.push_front(blk);
    CacheEntry e;
    e.block_id = blk;
    e.dirty = dirty;
    e.freq = 1;
    e.lru_it = m_lru_list.begin();
    m_cache_map[blk] = e;
  }

  void handle_tiered_cache(const HeteroRequest &req, HeteroCallback cb) {
    // Non-HBF pinned regions (e.g., activations / pinned HBM dense weights) stay in HBM
    if (!region_mapped_to_hbf(req.region)) {
      m_hbm_hits++;
      double done = m_hbm.access(req.addr, req.bytes, req.op == OpType::WRITE, req.arrival_ns);
      complete_demand(req, cb, true, false, false, done);
      return;
    }

    uint32_t blk_sz = std::max(4096u, m_cfg.cache_block_bytes);
    uint64_t blk = req.addr / blk_sz;
    auto it = m_cache_map.find(blk);

    if (req.op == OpType::WRITE) {
      if (m_cfg.write_policy == WritePolicy::LAZY_WRITEBACK) {
        // Write absorbed in HBM cache (only evictions write back to HBF!)
        m_hbm_hits++;
        insert_cache_block(blk, true, req.arrival_ns);
        double done = m_hbm.access(req.addr, req.bytes, true, req.arrival_ns);
        complete_demand(req, cb, true, false, false, done);
      } else {
        // Eager write-through: update HBM cache AND immediately program HBF
        m_hbf_misses++;
        insert_cache_block(blk, false, req.arrival_ns);
        double hbm_done = m_hbm.access(req.addr, req.bytes, true, req.arrival_ns);
        Request wr;
        wr.addr = req.addr;
        wr.bytes = req.bytes;
        wr.op = OpType::WRITE;
        wr.arrival_ns = hbm_done;
        m_hbf.submit(wr, [this, req, cb](const Completion &c) {
          complete_demand(req, cb, false, false, false, c.complete_ns);
        });
      }
      return;
    }

    // READ in Tiered Cache
    if (it != m_cache_map.end()) {
      m_hbm_hits++;
      touch_cache_entry(it->second);
      double done = m_hbm.access(req.addr, req.bytes, false, req.arrival_ns);
      complete_demand(req, cb, true, false, false, done);
      return;
    }

    // Read miss -> fetch from HBF, install into HBM cache, return to GPU
    m_hbf_misses++;
    double hbf_arr = req.arrival_ns;
    if (m_cfg.topology == PackagingTopology::CASCADED) {
      hbf_arr = m_hbm.reserve_cascade_relay(req.addr, 64, false, req.arrival_ns);
    }
    Request hr;
    hr.addr = blk * blk_sz;
    hr.bytes = std::min<uint32_t>(blk_sz, m_cfg.hbf.page_bytes);
    hr.op = OpType::READ;
    hr.arrival_ns = hbf_arr;
    m_hbf.submit(hr, [this, req, cb, blk, blk_sz](const Completion &c) {
      double arrived = c.complete_ns;
      if (m_cfg.topology == PackagingTopology::CASCADED) {
        arrived = m_hbm.reserve_cascade_relay(req.addr, blk_sz, false, arrived);
      }
      insert_cache_block(blk, false, arrived);
      // Fill HBM cache line + serve GPU
      double fill_done = m_hbm.access(req.addr, blk_sz, true, arrived, true, false);
      double done = m_hbm.access(req.addr, req.bytes, false, fill_done);
      complete_demand(req, cb, false, false, false, done);
    });
  }

  // Paradigm 3: Software/GPU-Driven Async Prefetch & Staging into HBM
  void touch_prefetch_lru(uint64_t blk) {
    auto pit = m_prefetch_lru_pos.find(blk);
    if (pit == m_prefetch_lru_pos.end()) return;
    m_prefetch_lru.erase(pit->second);
    m_prefetch_lru.push_front(blk);
    pit->second = m_prefetch_lru.begin();
  }

  void handle_async_prefetch(const HeteroRequest &req, HeteroCallback cb) {
    // Non-HBF regions (e.g., KV cache kept in HBM per HBFetch) or writes to HBM-resident regions
    if (!region_mapped_to_hbf(req.region)) {
      m_hbm_hits++;
      double done = m_hbm.access(req.addr, req.bytes, req.op == OpType::WRITE, req.arrival_ns);
      complete_demand(req, cb, true, false, false, done);
      return;
    }

    if (req.op == OpType::WRITE) {
      // Explicit write to HBF-resident region goes to HBF (or async writeback)
      m_hbf_misses++;
      Request wr{0, req.addr, req.bytes, OpType::WRITE, req.arrival_ns, req.user_tag};
      m_hbf.submit(wr, [this, req, cb](const Completion &c) {
        complete_demand(req, cb, false, false, false, c.complete_ns);
      });
      return;
    }

    uint32_t blk_sz = std::max(4096u, m_cfg.cache_block_bytes);
    uint64_t blk = req.addr / blk_sz;
    auto pit = m_prefetch_ready_ns.find(blk);
    if (pit != m_prefetch_ready_ns.end()) {
      touch_prefetch_lru(blk);
      double ready_ns = pit->second;
      if (ready_ns <= req.arrival_ns) {
        // Full prefetch hit: block is already migrated into HBM!
        m_hbm_hits++;
        m_prefetch_hits++;
        double done = m_hbm.access(req.addr, req.bytes, false, req.arrival_ns);
        complete_demand(req, cb, true, true, false, done);
        return;
      }
      if (std::isfinite(ready_ns)) {
        // Prefetch finished HBF read and is currently finishing HBM fill
        m_hbm_hits++;
        m_prefetch_inflight_hits++;
        double done = m_hbm.access(req.addr, req.bytes, false, ready_ns);
        complete_demand(req, cb, true, false, true, done);
        return;
      }
      // Prefetch is still in-flight in HBF -> coalesce demand read onto it!
      m_hbm_hits++;
      m_prefetch_inflight_hits++;
      m_prefetch_waiters[blk].push_back(PendingWaiter{req, std::move(cb)});
      return;
    }

    // Demand miss (unprefetched / mispredicted expert): fetch from HBF -> HBM -> GPU
    m_hbf_misses++;
    double hbf_arr = req.arrival_ns;
    if (m_cfg.topology == PackagingTopology::CASCADED) {
      hbf_arr = m_hbm.reserve_cascade_relay(req.addr, 64, false, req.arrival_ns);
    }
    Request hr{0, blk * blk_sz, std::min<uint32_t>(blk_sz, m_cfg.hbf.page_bytes),
               OpType::READ, hbf_arr, req.user_tag};
    m_hbf.submit(hr, [this, req, cb, blk, blk_sz](const Completion &c) {
      double arrived = c.complete_ns;
      if (m_cfg.topology == PackagingTopology::CASCADED) {
        arrived = m_hbm.reserve_cascade_relay(req.addr, blk_sz, false, arrived);
      }
      double hbm_ready = m_hbm.access(req.addr, blk_sz, true, arrived, true,
                                      m_cfg.interference_aware_hbm_sched);
      m_prefetch_ready_ns[blk] = hbm_ready;
      m_prefetch_lru.push_front(blk);
      m_prefetch_lru_pos[blk] = m_prefetch_lru.begin();
      double done = m_hbm.access(req.addr, req.bytes, false, hbm_ready);
      complete_demand(req, cb, false, false, false, done);
    });
  }

  HeteroConfig m_cfg;
  HbmSubSystem m_hbm;
  HbfDevice m_hbf;
  uint64_t m_next_req_id = 0;

  uint64_t m_demand_reads = 0;
  uint64_t m_demand_writes = 0;
  uint64_t m_demand_read_bytes = 0;
  uint64_t m_demand_write_bytes = 0;
  uint64_t m_hbm_hits = 0;
  uint64_t m_hbf_misses = 0;
  uint64_t m_prefetch_issued = 0;
  uint64_t m_prefetch_hits = 0;
  uint64_t m_prefetch_inflight_hits = 0;
  uint64_t m_cache_evictions = 0;
  uint64_t m_dirty_writebacks = 0;

  double m_first_arrival_ns = 1e30;
  double m_last_complete_ns = 0.0;
  std::vector<double> m_read_lats;
  std::vector<double> m_write_lats;

  // Tiered cache state
  std::list<uint64_t> m_lru_list;
  std::unordered_map<uint64_t, CacheEntry> m_cache_map;

  // Async prefetch staging buffer state
  std::unordered_map<uint64_t, double> m_prefetch_ready_ns;
  std::list<uint64_t> m_prefetch_lru;
  std::unordered_map<uint64_t, std::list<uint64_t>::iterator> m_prefetch_lru_pos;
  std::unordered_map<uint64_t, std::vector<PendingWaiter>> m_prefetch_waiters;
  std::vector<std::function<void()>> m_deferred_cbs;
};

}  // namespace libhbf

#endif  // HBF_HETERO_H
