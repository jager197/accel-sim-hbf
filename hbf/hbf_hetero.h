// HBF v0.7.0: HBM-HBF Heterogeneous Memory Coordination Layer (HeteroMemMgr)
//
// Couples a parameterized HBM3e/HBM4 channel timing model with the standalone
// OCP-faithful event-driven HBF kernel (libhbf::HbfDevice) on a unified
// nanosecond timeline.
//
// Strictly supports the three canonical GPU-HBF access paradigms and two
// physical packaging topologies:
//   Access Paradigms:
//     1. FLAT_PEER      : Direct-mapped physical addresses across HBM and HBF
//                         (all translation done in hardware; static region placement).
//     2. VIRTUAL_PAGING : OS/hardware-assisted virtual memory demand paging between
//                         HBM resident page frames and HBF backing store (page faults,
//                         page-table update & TLB shootdown, multi-4KiB page migration,
//                         in-flight fault coalescing, and dirty-page swap-out to HBF).
//     3. ASYNC_PREFETCH : Software/GPU-driven explicit IO prefetch & staging of HBF
//                         blocks into HBM-backed addresses, with configurable launch
//                         overhead (CPU-mediated vs GPU-initiated) and interference-
//                         aware HBM scheduling.
//   Packaging Topologies:
//     - BESIDE   : HBM and HBF co-packaged beside GPU on independent interposer ports.
//     - CASCADED : HBF cascaded behind HBM Base Die; HBF traffic traverses HBM relay
//                  interface (adds hop delay + contends with HBM channel bandwidth).

#ifndef HBF_HETERO_H
#define HBF_HETERO_H

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <list>
#include <memory>
#include <queue>
#include <unordered_map>
#include <vector>

#include "libhbf.h"

namespace libhbf {

enum class AccessParadigm : uint8_t {
  FLAT_PEER = 0,        // Paradigm 1: Direct-mapped physical addresses
  VIRTUAL_PAGING = 1,   // Paradigm 2: Virtual memory demand paging (HBF <-> HBM)
  TIERED_CACHE = 1,     // Backward-compatible alias for VIRTUAL_PAGING
  ASYNC_PREFETCH = 2,   // Paradigm 3a: Software/GPU-driven explicit IO migration into HBM DRAM
  BASE_DIE_STAGING = 3  // Paradigm 3b: Off-chip Base-Die SRAM staging buffer (SlipStream / H3)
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
  ACTIVATION = 3,
  ENGRAM_TABLE = 4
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

  // Paradigm 1 (Flat/Peer) placement flags (which logical regions map to HBF)
  bool place_dense_in_hbf = false;
  bool place_experts_in_hbf = true;
  bool place_kv_in_hbf = false;
  bool place_engram_in_hbf = true;

  // Paradigm 2 (Virtual Memory Paging) parameters
  uint32_t page_size_bytes = 4096;        // Paging granularity: 4 KiB, 64 KiB, 2 MiB
  uint64_t hbm_page_frames = 16384;       // Resident HBM page frame pool capacity
  double page_fault_service_ns = 15000.0; // Fault trap + page-table walk/update latency
  double tlb_shootdown_ns = 3000.0;       // TLB invalidation / shootdown latency on eviction
  CacheReplPolicy repl_policy = CacheReplPolicy::LRU;
  // Legacy cache aliases (if non-zero & different from defaults, honored cleanly)
  uint32_t cache_block_bytes = 0;
  uint64_t cache_capacity_blocks = 0;
  WritePolicy write_policy = WritePolicy::LAZY_WRITEBACK;

  // Paradigm 3a (Software-Driven Async Prefetch / Migration into HBM DRAM)
  uint64_t prefetch_buffer_blocks = 16384;
  double sw_launch_overhead_ns = 0.0;        // 0 ns for GPU-initiated Copy List; e.g. 25 us for CPU CE
  bool interference_aware_hbm_sched = true;  // Deprioritize migration writes behind SM demand reads

  // Paradigm 3b (Off-Chip Base-Die SRAM Staging Buffer: SlipStream vs H3)
  uint64_t staging_buffer_frames = 10240;    // Default 40 MiB (10,240 x 4 KiB; 16 MiB = 4,096)
  uint64_t sshr_max_inflight_pages = 9720;   // Per-GPU SSHR tracking window (~90 pages/SM x 108 SMs)
  bool staging_demand_paced = true;          // true = SlipStream SSHR pacing; false = H3 unpaced stream
  double base_die_sram_lat_ns = 45.0;        // Off-chip HBM Base-Die SRAM round-trip latency (ns)

  uint32_t effective_page_bytes() const {
    uint32_t sz = (cache_block_bytes > 0) ? cache_block_bytes : page_size_bytes;
    return std::max<uint32_t>(4096u, sz);
  }
  uint64_t effective_hbm_frames() const {
    return (cache_capacity_blocks > 0) ? cache_capacity_blocks : hbm_page_frames;
  }
};

struct HeteroRequest {
  uint64_t req_id = 0;
  uint64_t addr = 0;
  uint32_t bytes = 4096;
  OpType op = OpType::READ;
  TensorRegion region = TensorRegion::EXPERT_WEIGHTS;
  double arrival_ns = 0.0;
  uint64_t user_tag = 0;
  bool pinned_in_hbm = false;  // Optional per-tensor override (e.g. pinned hot experts)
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
  bool page_fault = false;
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
  // Virtual memory paging statistics
  uint64_t page_faults = 0;
  uint64_t major_page_faults = 0;
  uint64_t minor_page_faults = 0;
  uint64_t tlb_shootdowns = 0;
  uint64_t dirty_swapouts = 0;
  double total_fault_overhead_ns = 0.0;
  // Base-die SRAM staging statistics (SlipStream / H3)
  uint64_t staging_hits = 0;
  uint64_t staging_premature_evictions = 0;
  uint64_t staging_refetches = 0;

  double mean_read_lat_ns = 0.0;
  double p50_read_lat_ns = 0.0;
  double p95_read_lat_ns = 0.0;
  double p99_read_lat_ns = 0.0;
  double mean_write_lat_ns = 0.0;
  double p99_write_lat_ns = 0.0;
  double makespan_ns = 0.0;
  double eff_demand_bw_gbps = 0.0;
  double hbm_hit_rate = 0.0;

  uint64_t hbm_rw_turnarounds = 0;
  uint64_t hbm_row_misses = 0;
  double hbm_energy_j = 0.0;
  double total_cascade_wait_ns = 0.0;

  DeviceStats hbf;
};

// ============================================================================
// Parameterized HBM3e/HBM4 Channel Timing Model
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
    m_page_faults = m_major_page_faults = m_minor_page_faults = 0;
    m_tlb_shootdowns = 0;
    m_total_fault_overhead_ns = 0.0;
    m_staging_hits = m_staging_premature_evictions = m_staging_refetches = 0;
    m_staging_unconsumed_cnt = 0;
    m_first_arrival_ns = 1e30;
    m_last_complete_ns = 0.0;
    m_read_lats.clear();
    m_write_lats.clear();
    m_lru_list.clear();
    m_page_table.clear();
    m_inflight_faults.clear();
    m_prefetch_ready_ns.clear();
    m_prefetch_lru.clear();
    m_prefetch_lru_pos.clear();
    m_prefetch_waiters.clear();
    m_staging_map.clear();
    m_staging_fifo.clear();
    m_staging_waiters.clear();
    m_evicted_unconsumed_set.clear();
  }

  const HeteroConfig &config() const { return m_cfg; }
  HbfDevice &hbf() { return m_hbf; }
  const HbfDevice &hbf() const { return m_hbf; }
  uint64_t hbm_hits_count() const { return m_hbm_hits; }
  uint64_t hbf_misses_count() const { return m_hbf_misses; }

  // Software/GPU-driven Async Prefetch / Migration (ASYNC_PREFETCH or BASE_DIE_STAGING).
  void issue_prefetch(uint64_t addr, uint32_t bytes, double issue_ns) {
    if (m_cfg.paradigm == AccessParadigm::BASE_DIE_STAGING) {
      issue_base_die_stage(addr, bytes, issue_ns);
      return;
    }
    uint32_t blk_sz = m_cfg.effective_page_bytes();
    uint64_t b0 = addr / blk_sz;
    uint64_t b1 = (addr + bytes + blk_sz - 1) / blk_sz;
    double launch_t = issue_ns + m_cfg.sw_launch_overhead_ns;
    for (uint64_t blk = b0; blk < b1; ++blk) {
      auto pit = m_prefetch_ready_ns.find(blk);
      if (pit != m_prefetch_ready_ns.end()) {
        touch_prefetch_lru(blk);
        continue;
      }
      m_prefetch_issued++;
      if (m_prefetch_lru.size() >= m_cfg.prefetch_buffer_blocks && !m_prefetch_lru.empty()) {
        uint64_t victim = m_prefetch_lru.back();
        m_prefetch_lru.pop_back();
        m_prefetch_lru_pos.erase(victim);
        m_prefetch_ready_ns.erase(victim);
      }
      m_prefetch_ready_ns[blk] = std::numeric_limits<double>::infinity();
      m_prefetch_lru.push_front(blk);
      m_prefetch_lru_pos[blk] = m_prefetch_lru.begin();

      double hbf_issue = launch_t;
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
        double hbm_ready = m_hbm.access(
            page_addr, blk_sz, true, arrived_hbm,
            /*is_bg_migration=*/true,
            /*interference_aware=*/m_cfg.interference_aware_hbm_sched);
        m_prefetch_ready_ns[blk] = hbm_ready;
        auto wit = m_prefetch_waiters.find(blk);
        if (wit != m_prefetch_waiters.end()) {
          auto waiters = std::move(wit->second);
          m_prefetch_waiters.erase(wit);
          for (auto &w : waiters) {
            double start_hbm = std::max(w.req.arrival_ns, hbm_ready);
            double done = m_hbm.access(w.req.addr, w.req.bytes, false, start_hbm);
            complete_demand(w.req, w.cb, true, false, true, false, done);
          }
        }
      });
    }
  }

  uint64_t submit(HeteroRequest req, HeteroCallback cb = nullptr) {
    if (req.req_id == 0) req.req_id = ++m_next_req_id;
    if (req.arrival_ns < m_first_arrival_ns) m_first_arrival_ns = req.arrival_ns;

    if (req.arrival_ns > m_hbf.now_ns()) {
      m_hbf.run_until(req.arrival_ns);
    }

    switch (m_cfg.paradigm) {
      case AccessParadigm::FLAT_PEER:
        handle_flat_peer(req, std::move(cb));
        break;
      case AccessParadigm::VIRTUAL_PAGING:
        handle_virtual_paging(req, std::move(cb));
        break;
      case AccessParadigm::ASYNC_PREFETCH:
        handle_async_prefetch(req, std::move(cb));
        break;
      case AccessParadigm::BASE_DIE_STAGING:
        handle_base_die_staging(req, std::move(cb));
        break;
    }
    return req.req_id;
  }

  void finish() { m_hbf.run_all(); }

  bool step_one_event() { return m_hbf.step_one_event(); }

  void advance_to(double target_ns) {
    if (target_ns > m_hbf.now_ns()) m_hbf.run_until(target_ns);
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
    s.page_faults = m_page_faults;
    s.major_page_faults = m_major_page_faults;
    s.minor_page_faults = m_minor_page_faults;
    s.tlb_shootdowns = m_tlb_shootdowns;
    s.dirty_swapouts = m_dirty_writebacks;
    s.total_fault_overhead_ns = m_total_fault_overhead_ns;
    s.staging_hits = m_staging_hits;
    s.staging_premature_evictions = m_staging_premature_evictions;
    s.staging_refetches = m_staging_refetches;
    s.hbm_rw_turnarounds = m_hbm.n_rw_turnarounds;
    s.hbm_row_misses = m_hbm.n_row_misses;
    s.hbm_energy_j = m_hbm.total_energy_nj * 1e-9;
    s.total_cascade_wait_ns = m_hbm.total_cascade_wait_ns;
    s.hbf = m_hbf.stats();

    if (m_last_complete_ns > m_first_arrival_ns) {
      s.makespan_ns = m_last_complete_ns - m_first_arrival_ns;
      double total_bytes = (double)(m_demand_read_bytes + m_demand_write_bytes);
      s.eff_demand_bw_gbps = total_bytes / s.makespan_ns;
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
  struct PageFrameEntry {
    uint64_t vpn = 0;
    bool dirty = false;
    uint64_t freq = 1;
    std::list<uint64_t>::iterator lru_it;
  };

  struct PendingWaiter {
    HeteroRequest req;
    HeteroCallback cb;
  };

  struct InflightFault {
    uint32_t remaining_subpages = 0;
    double max_arrived_ns = 0.0;
    bool mark_dirty = false;
    std::vector<PendingWaiter> waiters;
  };

  static double pct(const std::vector<double> &sorted, double p) {
    if (sorted.empty()) return 0.0;
    size_t idx = (size_t)std::floor(p * (double)(sorted.size() - 1));
    if (idx >= sorted.size()) idx = sorted.size() - 1;
    return sorted[idx];
  }

  bool req_mapped_to_hbf(const HeteroRequest &req) const {
    if (req.pinned_in_hbm) return false;
    return region_mapped_to_hbf(req.region);
  }

  bool region_mapped_to_hbf(TensorRegion reg) const {
    switch (reg) {
      case TensorRegion::DENSE_WEIGHTS:  return m_cfg.place_dense_in_hbf;
      case TensorRegion::EXPERT_WEIGHTS: return m_cfg.place_experts_in_hbf;
      case TensorRegion::KV_CACHE:       return m_cfg.place_kv_in_hbf;
      case TensorRegion::ENGRAM_TABLE:   return m_cfg.place_engram_in_hbf;
      case TensorRegion::ACTIVATION:     return false;
    }
    return false;
  }

  void complete_demand(const HeteroRequest &req, const HeteroCallback &cb,
                       bool served_hbm, bool pf_hit, bool pf_inflight,
                       bool page_fault, double complete_ns) {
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
      c.page_fault = page_fault;
      c.arrival_ns = req.arrival_ns;
      c.complete_ns = complete_ns;
      c.user_tag = req.user_tag;
      cb(c);
    }
  }

  // Paradigm 1: Flat / Direct-Mapped Physical Addressing
  void handle_flat_peer(const HeteroRequest &req, HeteroCallback cb) {
    if (!req_mapped_to_hbf(req)) {
      m_hbm_hits++;
      double done = m_hbm.access(req.addr, req.bytes, req.op == OpType::WRITE, req.arrival_ns);
      complete_demand(req, cb, true, false, false, false, done);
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
      complete_demand(req, cb, false, false, false, false, done);
    });
  }

  // Paradigm 2: Virtual Memory Demand Paging (HBF <-> HBM Page Frames)
  void touch_page_frame(PageFrameEntry &e) {
    e.freq++;
    m_lru_list.erase(e.lru_it);
    m_lru_list.push_front(e.vpn);
    e.lru_it = m_lru_list.begin();
  }

  // Evicts one resident HBM page frame if pool is full; returns TLB shootdown penalty (ns).
  double evict_frame_if_full(double now_ns) {
    uint64_t cap = std::max<uint64_t>(1ull, m_cfg.effective_hbm_frames());
    if (m_page_table.size() + m_inflight_faults.size() < cap || m_lru_list.empty()) {
      return 0.0;
    }
    uint64_t victim_vpn = m_lru_list.back();
    if (m_cfg.repl_policy == CacheReplPolicy::LFU) {
      uint64_t min_f = ~0ull;
      auto rit = m_lru_list.rbegin();
      for (int k = 0; k < 8 && rit != m_lru_list.rend(); ++k, ++rit) {
        auto cit = m_page_table.find(*rit);
        if (cit != m_page_table.end() && cit->second.freq < min_f) {
          min_f = cit->second.freq;
          victim_vpn = *rit;
        }
      }
    }
    auto vit = m_page_table.find(victim_vpn);
    bool victim_dirty = (vit != m_page_table.end() && vit->second.dirty);
    if (vit != m_page_table.end()) {
      m_lru_list.erase(vit->second.lru_it);
      m_page_table.erase(vit);
    }
    m_cache_evictions++;
    m_tlb_shootdowns++;
    double shootdown_ns = m_cfg.tlb_shootdown_ns;
    m_total_fault_overhead_ns += shootdown_ns;

    // Dirty victim page swaps out asynchronously to HBF (split into 4 KiB HBF pages)
    if (victim_dirty) {
      m_dirty_writebacks++;
      uint32_t pg_sz = m_cfg.effective_page_bytes();
      uint32_t hbf_pg = std::max<uint32_t>(4096u, m_cfg.hbf.page_bytes);
      uint32_t n_sub = (pg_sz + hbf_pg - 1) / hbf_pg;
      uint64_t base_addr = victim_vpn * (uint64_t)pg_sz;
      double swap_start = m_hbm.access(base_addr, pg_sz, false, now_ns + shootdown_ns, true, false);
      for (uint32_t s = 0; s < n_sub; ++s) {
        uint64_t sub_addr = base_addr + (uint64_t)s * hbf_pg;
        double hbf_arr = swap_start;
        if (m_cfg.topology == PackagingTopology::CASCADED) {
          hbf_arr = m_hbm.reserve_cascade_relay(sub_addr, hbf_pg, true, swap_start);
        }
        Request wb;
        wb.addr = sub_addr;
        wb.bytes = hbf_pg;
        wb.op = OpType::WRITE;
        wb.arrival_ns = hbf_arr;
        m_hbf.submit(wb, nullptr);
      }
    }
    return shootdown_ns;
  }

  void install_resident_frame(uint64_t vpn, bool dirty) {
    auto it = m_page_table.find(vpn);
    if (it != m_page_table.end()) {
      if (dirty) it->second.dirty = true;
      touch_page_frame(it->second);
      return;
    }
    m_lru_list.push_front(vpn);
    PageFrameEntry e;
    e.vpn = vpn;
    e.dirty = dirty;
    e.freq = 1;
    e.lru_it = m_lru_list.begin();
    m_page_table[vpn] = e;
  }

  void handle_virtual_paging(const HeteroRequest &req, HeteroCallback cb) {
    // Non-HBF pinned regions (e.g. pinned activations / dense weights) remain permanently in HBM
    if (!req_mapped_to_hbf(req)) {
      m_hbm_hits++;
      double done = m_hbm.access(req.addr, req.bytes, req.op == OpType::WRITE, req.arrival_ns);
      complete_demand(req, cb, true, false, false, false, done);
      return;
    }

    uint32_t pg_sz = m_cfg.effective_page_bytes();
    uint64_t vpn = req.addr / (uint64_t)pg_sz;
    auto it = m_page_table.find(vpn);

    // Case 1: Resident Page Hit (TLB/Page-Table hit in HBM)
    if (it != m_page_table.end()) {
      m_hbm_hits++;
      if (req.op == OpType::WRITE) it->second.dirty = true;
      touch_page_frame(it->second);
      double done = m_hbm.access(req.addr, req.bytes, req.op == OpType::WRITE, req.arrival_ns);
      complete_demand(req, cb, true, false, false, false, done);
      return;
    }

    // Case 2: Page Fault already in flight for this VPN -> coalesce onto page lock
    auto fit = m_inflight_faults.find(vpn);
    if (fit != m_inflight_faults.end()) {
      m_hbf_misses++;
      if (req.op == OpType::WRITE) fit->second.mark_dirty = true;
      fit->second.waiters.push_back(PendingWaiter{req, std::move(cb)});
      return;
    }

    // Case 3: Write Miss -> Minor / Zero-Fill Allocation Page Fault in HBM (dirty bit=1;
    // swaps out to HBF later upon eviction, never write-through in virtual memory paging)
    if (req.op == OpType::WRITE) {
      m_hbf_misses++;
      m_page_faults++;
      m_minor_page_faults++;
      double t_ctrl = req.arrival_ns + m_cfg.page_fault_service_ns;
      m_total_fault_overhead_ns += m_cfg.page_fault_service_ns;
      t_ctrl += evict_frame_if_full(t_ctrl);
      install_resident_frame(vpn, /*dirty=*/true);
      double done = m_hbm.access(req.addr, req.bytes, true, t_ctrl);
      complete_demand(req, cb, false, false, false, true, done);
      return;
    }

    // Case 4: Read Miss -> Major Page Fault (Trap + PT update + TLB shootdown + HBF Page-In)
    m_hbf_misses++;
    m_page_faults++;
    m_major_page_faults++;
    double t_ctrl = req.arrival_ns + m_cfg.page_fault_service_ns;
    m_total_fault_overhead_ns += m_cfg.page_fault_service_ns;
    t_ctrl += evict_frame_if_full(t_ctrl);

    uint32_t hbf_pg = std::max<uint32_t>(4096u, m_cfg.hbf.page_bytes);
    uint32_t n_sub = (pg_sz + hbf_pg - 1) / hbf_pg;
    uint64_t base_addr = vpn * (uint64_t)pg_sz;

    InflightFault flt;
    flt.remaining_subpages = n_sub;
    flt.max_arrived_ns = t_ctrl;
    flt.mark_dirty = false;
    flt.waiters.push_back(PendingWaiter{req, std::move(cb)});
    m_inflight_faults[vpn] = std::move(flt);

    for (uint32_t s = 0; s < n_sub; ++s) {
      uint64_t sub_addr = base_addr + (uint64_t)s * hbf_pg;
      double hbf_arr = t_ctrl;
      if (m_cfg.topology == PackagingTopology::CASCADED) {
        hbf_arr = m_hbm.reserve_cascade_relay(sub_addr, 64, false, t_ctrl);
      }
      Request hr;
      hr.addr = sub_addr;
      hr.bytes = hbf_pg;
      hr.op = OpType::READ;
      hr.arrival_ns = hbf_arr;
      m_hbf.submit(hr, [this, vpn, base_addr, pg_sz, sub_addr, hbf_pg](const Completion &c) {
        double arrived = c.complete_ns;
        if (m_cfg.topology == PackagingTopology::CASCADED) {
          arrived = m_hbm.reserve_cascade_relay(sub_addr, hbf_pg, false, arrived);
        }
        auto itf = m_inflight_faults.find(vpn);
        if (itf == m_inflight_faults.end()) return;
        if (arrived > itf->second.max_arrived_ns) itf->second.max_arrived_ns = arrived;
        if (--itf->second.remaining_subpages > 0) return;

        // Entire virtual page migrated in from HBF -> fill HBM frame & resume all waiting ops
        double page_arr = itf->second.max_arrived_ns;
        bool mk_dirty = itf->second.mark_dirty;
        auto waiters = std::move(itf->second.waiters);
        m_inflight_faults.erase(itf);

        install_resident_frame(vpn, mk_dirty);
        double fill_done = m_hbm.access(base_addr, pg_sz, true, page_arr, true, false);
        for (auto &w : waiters) {
          double start_hbm = std::max(w.req.arrival_ns, fill_done);
          double done = m_hbm.access(w.req.addr, w.req.bytes,
                                     w.req.op == OpType::WRITE, start_hbm);
          complete_demand(w.req, w.cb, false, false, false, true, done);
        }
      });
    }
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
    if (!req_mapped_to_hbf(req)) {
      m_hbm_hits++;
      double done = m_hbm.access(req.addr, req.bytes, req.op == OpType::WRITE, req.arrival_ns);
      complete_demand(req, cb, true, false, false, false, done);
      return;
    }

    if (req.op == OpType::WRITE) {
      m_hbf_misses++;
      Request wr{0, req.addr, req.bytes, OpType::WRITE, req.arrival_ns, req.user_tag};
      m_hbf.submit(wr, [this, req, cb](const Completion &c) {
        complete_demand(req, cb, false, false, false, false, c.complete_ns);
      });
      return;
    }

    uint32_t blk_sz = m_cfg.effective_page_bytes();
    uint64_t blk = req.addr / blk_sz;
    auto pit = m_prefetch_ready_ns.find(blk);
    if (pit != m_prefetch_ready_ns.end()) {
      touch_prefetch_lru(blk);
      double ready_ns = pit->second;
      if (ready_ns <= req.arrival_ns) {
        m_hbm_hits++;
        m_prefetch_hits++;
        double done = m_hbm.access(req.addr, req.bytes, false, req.arrival_ns);
        complete_demand(req, cb, true, true, false, false, done);
        return;
      }
      if (std::isfinite(ready_ns)) {
        m_hbm_hits++;
        m_prefetch_inflight_hits++;
        double done = m_hbm.access(req.addr, req.bytes, false, ready_ns);
        complete_demand(req, cb, true, false, true, false, done);
        return;
      }
      m_hbm_hits++;
      m_prefetch_inflight_hits++;
      m_prefetch_waiters[blk].push_back(PendingWaiter{req, std::move(cb)});
      return;
    }

    // Demand miss (unprefetched / mispredicted expert): fetch from HBF -> HBM -> GPU
    m_hbf_misses++;
    double hbf_arr = req.arrival_ns + m_cfg.sw_launch_overhead_ns;
    if (m_cfg.topology == PackagingTopology::CASCADED) {
      hbf_arr = m_hbm.reserve_cascade_relay(req.addr, 64, false, hbf_arr);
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
      complete_demand(req, cb, false, false, false, false, done);
    });
  }

  // Paradigm 3b: Off-Chip Base-Die SRAM Staging Buffer (SlipStream vs H3)
  struct StagingEntry {
    double ready_ns = std::numeric_limits<double>::infinity();
    bool consumed = false;
    bool was_evicted_unconsumed = false;
    std::list<uint64_t>::iterator fifo_it;
  };

  void evict_one_staging_slot(bool prefer_consumed) {
    if (m_staging_fifo.empty()) return;
    if (prefer_consumed) {
      // SlipStream consume-once recycling: free already-consumed pages first
      for (auto it = m_staging_fifo.rbegin(); it != m_staging_fifo.rend(); ++it) {
        uint64_t cand = *it;
        auto mit = m_staging_map.find(cand);
        if (mit != m_staging_map.end() && mit->second.consumed) {
          m_staging_fifo.erase(mit->second.fifo_it);
          m_staging_map.erase(mit);
          return;
        }
      }
    }
    uint64_t victim = m_staging_fifo.back();
    m_staging_fifo.pop_back();
    auto mit = m_staging_map.find(victim);
    if (mit != m_staging_map.end()) {
      if (!mit->second.consumed) {
        m_staging_premature_evictions++;
        if (m_staging_unconsumed_cnt > 0) m_staging_unconsumed_cnt--;
        m_evicted_unconsumed_set[victim] = true;
      }
      m_staging_map.erase(mit);
    }
  }

  void issue_base_die_stage(uint64_t addr, uint32_t bytes, double issue_ns) {
    uint32_t blk_sz = m_cfg.effective_page_bytes();
    uint64_t b0 = addr / blk_sz;
    uint64_t b1 = (addr + bytes + blk_sz - 1) / blk_sz;
    uint64_t cap = std::max<uint64_t>(1ull, m_cfg.staging_buffer_frames);
    uint64_t max_lead = m_cfg.staging_demand_paced
                            ? std::min<uint64_t>(cap, std::max<uint64_t>(1ull, m_cfg.sshr_max_inflight_pages))
                            : ~0ull;

    for (uint64_t blk = b0; blk < b1; ++blk) {
      if (m_staging_map.find(blk) != m_staging_map.end()) continue;

      // In SlipStream demand-paced mode, SSHR first-demand release prevents lookahead
      // from exceeding buffer/SSHR capacity and overrunning unconsumed pages.
      if (m_cfg.staging_demand_paced && m_staging_unconsumed_cnt >= max_lead) {
        // SSHR full: cannot issue further ahead until demand consumes older staged pages
        return;
      }

      if (m_staging_map.size() >= cap) {
        evict_one_staging_slot(/*prefer_consumed=*/m_cfg.staging_demand_paced);
      }

      m_prefetch_issued++;
      m_staging_fifo.push_front(blk);
      StagingEntry se;
      se.ready_ns = std::numeric_limits<double>::infinity();
      se.consumed = false;
      se.fifo_it = m_staging_fifo.begin();
      m_staging_map[blk] = se;
      m_staging_unconsumed_cnt++;

      uint64_t page_addr = blk * blk_sz;
      Request r;
      r.addr = page_addr;
      r.bytes = std::min<uint32_t>(blk_sz, m_cfg.hbf.page_bytes);
      r.op = OpType::READ;
      r.arrival_ns = issue_ns;
      r.user_tag = 0x57A6E00000000001ull;  // Speculative staging prefetch (handled via m_staging_waiters)
      m_hbf.submit(r, [this, blk, page_addr, blk_sz](const Completion &c) {
        double ready = c.complete_ns + m_cfg.base_die_sram_lat_ns;
        auto sit = m_staging_map.find(blk);
        if (sit != m_staging_map.end()) {
          sit->second.ready_ns = ready;
        }
        auto wit = m_staging_waiters.find(blk);
        if (wit != m_staging_waiters.end()) {
          auto waiters = std::move(wit->second);
          m_staging_waiters.erase(wit);
          for (auto &w : waiters) {
            double done = std::max(w.req.arrival_ns, ready) + m_cfg.base_die_sram_lat_ns;
            if (m_cfg.topology == PackagingTopology::CASCADED) {
              done = m_hbm.reserve_cascade_relay(page_addr, w.req.bytes, false, done);
            }
            complete_demand(w.req, w.cb, true, false, true, false, done);
          }
        }
      });
    }
  }

  void handle_base_die_staging(const HeteroRequest &req, HeteroCallback cb) {
    if (!req_mapped_to_hbf(req)) {
      m_hbm_hits++;
      double done = m_hbm.access(req.addr, req.bytes, req.op == OpType::WRITE, req.arrival_ns);
      complete_demand(req, cb, true, false, false, false, done);
      return;
    }
    if (req.op == OpType::WRITE) {
      m_hbf_misses++;
      Request wr{0, req.addr, req.bytes, OpType::WRITE, req.arrival_ns, req.user_tag};
      m_hbf.submit(wr, [this, req, cb](const Completion &c) {
        complete_demand(req, cb, false, false, false, false, c.complete_ns);
      });
      return;
    }

    uint32_t blk_sz = m_cfg.effective_page_bytes();
    uint64_t blk = req.addr / blk_sz;
    auto sit = m_staging_map.find(blk);
    if (sit != m_staging_map.end()) {
      bool first_consume = !sit->second.consumed;
      if (first_consume) {
        sit->second.consumed = true;
        if (m_staging_unconsumed_cnt > 0) m_staging_unconsumed_cnt--;
      }
      double ready = sit->second.ready_ns;
      if (ready <= req.arrival_ns) {
        m_hbm_hits++;
        m_prefetch_hits++;
        m_staging_hits++;
        double done = req.arrival_ns + m_cfg.base_die_sram_lat_ns;
        if (m_cfg.topology == PackagingTopology::CASCADED) {
          done = m_hbm.reserve_cascade_relay(req.addr, req.bytes, false, done);
        }
        complete_demand(req, cb, true, true, false, false, done);
        return;
      }
      m_hbm_hits++;
      m_prefetch_inflight_hits++;
      m_staging_hits++;
      m_staging_waiters[blk].push_back(PendingWaiter{req, std::move(cb)});
      return;
    }

    // Staging buffer miss (either unprefetched or prematurely evicted by unpaced stream!)
    m_hbf_misses++;
    if (m_evicted_unconsumed_set.erase(blk) > 0) {
      m_staging_refetches++;
    }
    Request hr{0, blk * blk_sz, std::min<uint32_t>(blk_sz, m_cfg.hbf.page_bytes),
               OpType::READ, req.arrival_ns, req.user_tag};
    m_hbf.submit(hr, [this, req, cb](const Completion &c) {
      double done = c.complete_ns + m_cfg.base_die_sram_lat_ns;
      if (m_cfg.topology == PackagingTopology::CASCADED) {
        done = m_hbm.reserve_cascade_relay(req.addr, req.bytes, false, done);
      }
      complete_demand(req, cb, false, false, false, false, done);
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
  uint64_t m_page_faults = 0;
  uint64_t m_major_page_faults = 0;
  uint64_t m_minor_page_faults = 0;
  uint64_t m_tlb_shootdowns = 0;
  double m_total_fault_overhead_ns = 0.0;
  uint64_t m_staging_hits = 0;
  uint64_t m_staging_premature_evictions = 0;
  uint64_t m_staging_refetches = 0;
  uint64_t m_staging_unconsumed_cnt = 0;

  double m_first_arrival_ns = 1e30;
  double m_last_complete_ns = 0.0;
  std::vector<double> m_read_lats;
  std::vector<double> m_write_lats;

  // Virtual memory paging state (HBM resident page table + in-flight faults)
  std::list<uint64_t> m_lru_list;
  std::unordered_map<uint64_t, PageFrameEntry> m_page_table;
  std::unordered_map<uint64_t, InflightFault> m_inflight_faults;

  // Async prefetch staging buffer state
  std::unordered_map<uint64_t, double> m_prefetch_ready_ns;
  std::list<uint64_t> m_prefetch_lru;
  std::unordered_map<uint64_t, std::list<uint64_t>::iterator> m_prefetch_lru_pos;
  std::unordered_map<uint64_t, std::vector<PendingWaiter>> m_prefetch_waiters;

  // Base-die SRAM staging buffer state
  std::unordered_map<uint64_t, StagingEntry> m_staging_map;
  std::list<uint64_t> m_staging_fifo;
  std::unordered_map<uint64_t, std::vector<PendingWaiter>> m_staging_waiters;
  std::unordered_map<uint64_t, bool> m_evicted_unconsumed_set;
};

}  // namespace libhbf

#endif  // HBF_HETERO_H
