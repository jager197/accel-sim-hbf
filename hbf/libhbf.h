// HBF v0.7.0: Standalone Event-Driven OCP-Faithful HBF Kernel (libhbf)
//
// Decouples the validated OCP HBF v0.7.0 hardware model from GPGPU-Sim's
// per-cycle tick polling into a reusable, zero-dependency C++17 discrete-event
// simulation kernel shared by both microarchitectural adapters and fast
// system-level / LLM serving simulators.
//
// Directly reuses the exact same OCP building blocks as hbf_controller_t:
//   - hbf_topology.h : Channel -> Core TSV -> Die -> Bank -> Plane -> 2x Latch
//   - hbf_link.h     : Full-duplex UCIe-A x64 / AoU Format-6 SG1/SG2/SG3
//   - hbf_ecc.h      : Layer-1 3D TLC RBER + Layer-2 Progressive Multi-Level LDPC
//   - hbf_thermal.h  : DRAMPower energy + RC thermal + OCP Table 34 4-state CATTRIP/AXI Ready
//
// Execution complexity: O(log N) per request event — zero idle cycle polling!

#ifndef HBF_LIBHBF_H
#define HBF_LIBHBF_H

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <queue>
#include <unordered_map>
#include <utility>
#include <vector>

#include "hbf_ecc.h"
#include "hbf_link.h"
#include "hbf_thermal.h"
#include "hbf_topology.h"

namespace libhbf {

enum class OpType : uint8_t { READ = 0, WRITE = 1 };

enum class ReqStatus : uint8_t {
  OK = 0,
  FORWARDED_HIT = 1,      // OCP §5.4.3 Pending Write Forwarding hit
  MISSING_FRAG_0xA = 2,   // OCP §5.4.3 Missing-fragment 0xA status
  UECC_ERROR = 3          // Uncorrectable LDPC codeword failure
};

struct StageTimingNs {
  double enqueue_ns = 0.0;
  double admit_ns = 0.0;
  double tx_done_ns = 0.0;
  double plane_start_ns = 0.0;
  double sense_or_prog_done_ns = 0.0;
  double tsv_done_ns = 0.0;
  double ecc_done_ns = 0.0;
  double complete_ns = 0.0;
};

struct Request {
  uint64_t req_id = 0;
  uint64_t addr = 0;       // Byte address relative to HBF address space
  uint32_t bytes = 4096;   // 64 B .. 4096 B (page-aligned or sub-page)
  OpType op = OpType::READ;
  double arrival_ns = 0.0;
  uint64_t user_tag = 0;
};

struct Completion {
  uint64_t req_id = 0;
  uint64_t addr = 0;
  uint32_t bytes = 0;
  OpType op = OpType::READ;
  ReqStatus status = ReqStatus::OK;
  bool latch_hit = false;
  uint8_t ldpc_level = 0;
  uint32_t channel_id = 0;
  uint32_t plane_id = 0;
  double arrival_ns = 0.0;
  double complete_ns = 0.0;
  StageTimingNs stages;
  uint64_t user_tag = 0;
};

using CompletionCallback = std::function<void(const Completion &)>;

struct DeviceConfig {
  // OCP HBF v0.7.0 physical hierarchy defaults (SG3 16-ch, 128 planes/ch)
  uint32_t num_channels = 16;
  uint32_t dies_per_channel = 4;
  uint32_t banks_per_channel = 16;
  uint32_t planes_per_bank = 8;
  uint32_t tsv_buses_per_channel = 2;
  double tsv_bw_gbps_per_bus = 128.0;
  uint32_t page_bytes = 4096;
  uint32_t pages_per_block = 256;
  uint32_t zones_per_channel = 1024;
  uint32_t pages_per_zone = 8192;  // 32 MiB/zone -> 1024 zones = 32 GiB/ch

  // Link specification (speed_grade: 1=SG1, 2=SG2, 3=SG3, 0=custom_bw_gbps)
  uint32_t speed_grade = 3;
  double custom_channel_bw_gbps = 192.0;
  uint32_t axi_ports = 4;
  uint32_t link_overhead_bytes = 10;

  // NAND media timings (ns)
  double t_r_ns = 15000.0;           // 15 us sensing (configurable; e.g. 2 us SLC-like / 15 us TLC)
  double t_prog_ns = 200000.0;       // 200 us program
  double t_erase_ns = 2000000.0;     // 2000 us erase
  double t_cmd_decode_ns = 40.0;     // Base-die command decode
  double t_latch_hit_ns = 181.0;     // Valid page-latch fast hit (bypass NAND sensing)
  bool enable_dual_latch = true;

  // Bounded Program Suspend / Resume
  bool prog_suspend_enabled = true;
  double t_susp_ns = 10000.0;        // 10 us suspend overhead
  double t_res_ns = 10000.0;         // 10 us resume overhead
  double min_prog_slice_ns = 10000.0; // Minimum uninterrupted program progress before suspend
  uint32_t max_suspends_per_prog = 8;

  // Concurrency, write aggregation & OCP §5.4.3 forwarding
  uint32_t max_active_planes_total = 2048;  // Stack-wide power budget
  uint32_t max_outstanding_reads_per_ch = 256;
  uint32_t max_outstanding_writes_per_ch = 64;
  bool write_aggregation_enabled = true;
  bool pending_write_forwarding = true;
  double write_agg_timeout_ns = 50000.0;
  uint32_t channel_map_mode = 0;  // 0 = 4 KiB interleave across channels, 1 = partition

  // Layer-1/2 ECC & OCP Table 34 Thermal sub-configs
  hbf_ecc_config_t ecc = hbf_default_ecc_config();
  hbf_thermal_config_t thermal = hbf_default_thermal_config();
  double thermal_poll_ns = 10000.0;  // Event-driven RC integration step while busy
};

struct DeviceStats {
  uint64_t total_reads = 0;
  uint64_t total_writes = 0;
  uint64_t total_read_bytes = 0;
  uint64_t total_write_bytes = 0;
  uint64_t latch_hits = 0;
  uint64_t forward_hits = 0;
  uint64_t missing_0xA = 0;
  uint64_t prog_suspends = 0;
  uint64_t prog_resumes = 0;
  uint64_t zone_swaps = 0;
  uint64_t events_processed = 0;
  uint64_t severe_axi_halts = 0;

  double sim_time_ns = 0.0;
  double mean_read_lat_ns = 0.0;
  double p50_read_lat_ns = 0.0;
  double p95_read_lat_ns = 0.0;
  double p99_read_lat_ns = 0.0;
  double mean_write_lat_ns = 0.0;
  double p99_write_lat_ns = 0.0;

  // Mean 6-stage read breakdown (ns)
  double mean_stage_admit_ns = 0.0;
  double mean_stage_queue_ns = 0.0;
  double mean_stage_sense_ns = 0.0;
  double mean_stage_tsv_ns = 0.0;
  double mean_stage_ecc_ns = 0.0;
  double mean_stage_ucie_rx_ns = 0.0;

  // ECC & Thermal rollups
  uint64_t ldpc_level_counts[HBF_LDPC_NUM_LEVELS] = {};
  uint64_t ldpc_uecc = 0;
  double avg_rber = 0.0;
  double peak_temp_c = 0.0;
  double final_temp_c = 0.0;
  double peak_power_w = 0.0;
  double total_energy_j = 0.0;
  uint64_t cattrip_assertions = 0;
};

// ============================================================================
// Standalone Event-Driven OCP HBF Device (libhbf::HbfDevice)
// ============================================================================
class HbfDevice {
 public:
  explicit HbfDevice(const DeviceConfig &cfg = DeviceConfig()) : m_cfg(cfg) {
    init();
  }

  void reset(const DeviceConfig &cfg) {
    m_cfg = cfg;
    init();
  }

  const DeviceConfig &config() const { return m_cfg; }
  double now_ns() const { return m_now_ns; }
  bool idle() const { return m_eq.empty() && m_active_planes == 0 && m_deferred_admits.empty(); }

  // OCP §11.4.1 O(1) Zone-Level SRAM remapping swap (zero media copy on wear-level swap).
  bool swap_zones(uint32_t channel_id, uint32_t logical_z1, uint32_t logical_z2) {
    if (channel_id >= m_channels.size()) return false;
    auto &zmap = m_channels[channel_id].zone_map;
    if (logical_z1 >= zmap.size() || logical_z2 >= zmap.size()) return false;
    std::swap(zmap[logical_z1], zmap[logical_z2]);
    m_zone_swaps++;
    return true;
  }

  uint32_t lookup_physical_zone(uint32_t channel_id, uint32_t logical_z) const {
    if (channel_id >= m_channels.size()) return logical_z;
    const auto &zmap = m_channels[channel_id].zone_map;
    return logical_z < zmap.size() ? zmap[logical_z] : logical_z;
  }

  // Enqueue a Host/GPU request at req.arrival_ns (clamped to >= now_ns).
  uint64_t submit(Request req, CompletionCallback cb = nullptr) {
    if (req.req_id == 0) req.req_id = ++m_next_req_id;
    if (req.arrival_ns < m_now_ns) req.arrival_ns = m_now_ns;
    auto txn = std::make_shared<Txn>();
    txn->req = req;
    txn->cb = std::move(cb);
    txn->stages.enqueue_ns = req.arrival_ns;
    m_txns[req.req_id] = txn;
    push_event(req.arrival_ns, EventKind::ARRIVAL, req.req_id, 0, 0);
    return req.req_id;
  }

  // Advance event engine up to target_ns (exact event jumps; zero idle polling).
  void run_until(double target_ns) {
    while (!m_eq.empty() && m_eq.top().time_ns <= target_ns) {
      Event ev = m_eq.top();
      m_eq.pop();
      advance_clock(ev.time_ns);
      dispatch_event(ev);
    }
    if (target_ns > m_now_ns) {
      advance_clock(target_ns);
    }
  }

  // Run until all submitted requests complete and drain.
  void run_all() {
    while (!m_eq.empty()) {
      Event ev = m_eq.top();
      m_eq.pop();
      advance_clock(ev.time_ns);
      dispatch_event(ev);
    }
    // Flush any remaining open write-aggregation buffers cleanly.
    flush_all_write_buffers();
    while (!m_eq.empty()) {
      Event ev = m_eq.top();
      m_eq.pop();
      advance_clock(ev.time_ns);
      dispatch_event(ev);
    }
  }

  // Step-tick adapter helper for cycle-accurate frontends (e.g., Accel-Sim).
  void step_tick(double dt_ns) { run_until(m_now_ns + dt_ns); }

  // Process exactly one earliest discrete event without draining future background
  // prefetches; returns false only when no events or open write buffers remain.
  bool step_one_event() {
    if (m_eq.empty()) {
      flush_all_write_buffers();
      if (m_eq.empty()) return false;
    }
    Event ev = m_eq.top();
    m_eq.pop();
    advance_clock(ev.time_ns);
    dispatch_event(ev);
    return true;
  }

  // Explicit flush of all open write-aggregation buffers at current time.
  void flush_all_write_buffers() {
    for (uint32_t c = 0; c < m_channels.size(); ++c) {
      std::vector<uint64_t> pages;
      for (const auto &kv : m_channels[c].write_buffers) pages.push_back(kv.first);
      for (uint64_t p : pages) flush_write_buffer(c, p);
    }
  }

  DeviceStats stats() const {
    DeviceStats s = {};
    s.total_reads = m_total_reads;
    s.total_writes = m_total_writes;
    s.total_read_bytes = m_total_read_bytes;
    s.total_write_bytes = m_total_write_bytes;
    s.latch_hits = m_latch_hits;
    s.forward_hits = m_forward_hits;
    s.missing_0xA = m_missing_0xA;
    s.prog_suspends = m_prog_suspends;
    s.prog_resumes = m_prog_resumes;
    s.zone_swaps = m_zone_swaps;
    s.events_processed = m_events_processed;
    s.severe_axi_halts = m_severe_axi_halts;
    s.sim_time_ns = m_now_ns;

    if (!m_read_lats.empty()) {
      auto r = m_read_lats;
      std::sort(r.begin(), r.end());
      double sum = 0.0;
      for (double v : r) sum += v;
      s.mean_read_lat_ns = sum / (double)r.size();
      s.p50_read_lat_ns = percentile(r, 0.50);
      s.p95_read_lat_ns = percentile(r, 0.95);
      s.p99_read_lat_ns = percentile(r, 0.99);
    }
    if (!m_write_lats.empty()) {
      auto w = m_write_lats;
      std::sort(w.begin(), w.end());
      double sum = 0.0;
      for (double v : w) sum += v;
      s.mean_write_lat_ns = sum / (double)w.size();
      s.p99_write_lat_ns = percentile(w, 0.99);
    }
    if (m_total_reads > 0) {
      double inv = 1.0 / (double)m_total_reads;
      s.mean_stage_admit_ns = m_sum_stage_admit_ns * inv;
      s.mean_stage_queue_ns = m_sum_stage_queue_ns * inv;
      s.mean_stage_sense_ns = m_sum_stage_sense_ns * inv;
      s.mean_stage_tsv_ns = m_sum_stage_tsv_ns * inv;
      s.mean_stage_ecc_ns = m_sum_stage_ecc_ns * inv;
      s.mean_stage_ucie_rx_ns = m_sum_stage_ucie_rx_ns * inv;
    }

    for (unsigned i = 0; i < HBF_LDPC_NUM_LEVELS; ++i) {
      s.ldpc_level_counts[i] = m_ecc.n_level_counts[i];
    }
    s.ldpc_uecc = m_ecc.n_uncorrectable;
    s.avg_rber = m_ecc.avg_rber();
    s.peak_temp_c = m_thermal.peak_temperature_c();
    s.final_temp_c = m_thermal.temperature_c();
    s.peak_power_w = m_thermal.peak_power_w();
    s.total_energy_j = m_thermal.total_energy_j();
    s.cattrip_assertions = m_thermal.n_cattrip_assertions;
    return s;
  }

  const hbf_ecc_model_t &ecc_model() const { return m_ecc; }
  const hbf_thermal_model_t &thermal_model() const { return m_thermal; }

 private:
  enum class EventKind : uint8_t {
    ARRIVAL = 0,
    PLANE_DONE = 1,
    COMPLETION = 2,
    THERMAL_WAKE = 3,
    WB_TIMEOUT = 4,
    SUSPEND_ELIGIBLE = 5
  };

  struct Event {
    double time_ns;
    uint64_t seq;
    EventKind kind;
    uint64_t id;
    uint32_t ch;
    uint32_t plane;
    bool operator>(const Event &o) const {
      if (time_ns != o.time_ns) return time_ns > o.time_ns;
      return seq > o.seq;
    }
  };

  struct Txn {
    Request req;
    CompletionCallback cb;
    StageTimingNs stages;
    uint32_t channel_id = 0;
    uint32_t local_plane = 0;
    uint64_t global_page = 0;
    uint64_t phys_block_key = 0;
    bool latch_hit = false;
    uint8_t ldpc_level = 0;
    ReqStatus status = ReqStatus::OK;
    uint32_t extra_senses = 0;
    uint32_t soft_steps = 0;
    // Coalesced sub-page write requests in a single 4 KiB DLU program
    std::vector<std::shared_ptr<Txn>> coalesced_writes;
    // Coalesced in-flight read requests sharing the same 4 KiB page sensing (MSHR / Latch SENSING hit)
    std::vector<std::shared_ptr<Txn>> coalesced_reads;
  };

  struct WriteAggEntry {
    uint64_t page_id = 0;
    uint32_t covered_bytes = 0;
    std::vector<uint8_t> byte_mask;  // 64B chunk bitmap (64 entries for 4KiB)
    std::vector<std::shared_ptr<Txn>> txns;
    double first_arrival_ns = 0.0;
    uint64_t timeout_gen = 0;
  };

  struct PlaneState {
    enum State : uint8_t { IDLE = 0, READING = 1, PROGRAMMING = 2 } state = IDLE;
    std::shared_ptr<Txn> active;
    double active_start_ns = 0.0;
    uint64_t active_gen = 0;

    // Suspended write context (OCP bounded Program Suspend/Resume)
    std::shared_ptr<Txn> suspended_write;
    double suspended_rem_ns = 0.0;
    double prog_uninterrupted_ns = 0.0;
    uint32_t suspend_count = 0;

    // 2x Page Latches per Plane (OCP HBF / HBF-DES semantics)
    uint64_t latch_page[2] = {~0ull, ~0ull};
    uint8_t latch_next_slot = 0;

    std::queue<std::shared_ptr<Txn>> read_q;
    std::queue<std::shared_ptr<Txn>> write_q;
    std::unordered_map<uint64_t, std::shared_ptr<Txn>> inflight_read_pages;
    bool in_waiting_list = false;
    bool suspend_timer_armed = false;

    bool latch_contains(uint64_t page) const {
      return latch_page[0] == page || latch_page[1] == page;
    }
    void latch_install(uint64_t page) {
      if (latch_contains(page)) return;
      latch_page[latch_next_slot & 1u] = page;
      latch_next_slot ^= 1u;
    }
    void latch_invalidate(uint64_t page) {
      if (latch_page[0] == page) latch_page[0] = ~0ull;
      if (latch_page[1] == page) latch_page[1] = ~0ull;
    }
  };

  struct ChannelState {
    uint32_t id = 0;
    hbf_topology_t topo;
    hbf_ucie_spec_t link_spec;
    double raw_bytes_per_ns = 256.0;
    double tx_free_ns = 0.0;
    double rx_free_ns = 0.0;
    std::vector<double> tsv_free_ns;
    double tsv_bytes_per_ns = 128.0;
    std::vector<uint32_t> zone_map;
    std::vector<PlaneState> planes;
    std::unordered_map<uint64_t, WriteAggEntry> write_buffers;
    uint32_t outstanding_reads = 0;
    uint32_t outstanding_writes = 0;
  };

  static double percentile(const std::vector<double> &sorted, double p) {
    if (sorted.empty()) return 0.0;
    size_t idx = (size_t)std::floor(p * (double)(sorted.size() - 1));
    if (idx >= sorted.size()) idx = sorted.size() - 1;
    return sorted[idx];
  }

  void init() {
    m_now_ns = 0.0;
    m_last_thermal_ns = 0.0;
    m_seq = 0;
    m_next_req_id = 0;
    m_active_planes = 0;
    m_thermal_wake_scheduled = false;
    while (!m_eq.empty()) m_eq.pop();
    m_txns.clear();
    m_deferred_admits.clear();
    while (!m_waiting_planes.empty()) m_waiting_planes.pop();
    m_read_lats.clear();
    m_write_lats.clear();

    m_total_reads = m_total_writes = 0;
    m_total_read_bytes = m_total_write_bytes = 0;
    m_latch_hits = m_forward_hits = m_missing_0xA = 0;
    m_prog_suspends = m_prog_resumes = m_zone_swaps = 0;
    m_events_processed = m_severe_axi_halts = 0;
    m_sum_stage_admit_ns = m_sum_stage_queue_ns = m_sum_stage_sense_ns = 0.0;
    m_sum_stage_tsv_ns = m_sum_stage_ecc_ns = m_sum_stage_ucie_rx_ns = 0.0;

    m_ecc.configure(m_cfg.ecc);
    m_ecc.reset_rng();
    m_thermal.configure(m_cfg.thermal, 1000.0);  // 1 tick = 1 ns

    uint32_t nch = std::max(1u, m_cfg.num_channels);
    uint32_t units_per_ch = std::max(1u, m_cfg.banks_per_channel * std::max(1u, m_cfg.planes_per_bank));
    hbf_ucie_spec_t lspec = hbf_make_ucie_spec(
        m_cfg.speed_grade, m_cfg.custom_channel_bw_gbps,
        m_cfg.axi_ports, m_cfg.link_overhead_bytes);

    m_channels.clear();
    m_channels.resize(nch);
    for (uint32_t c = 0; c < nch; ++c) {
      ChannelState &ch = m_channels[c];
      ch.id = c;
      ch.topo = hbf_topology_t(c, c * units_per_ch, units_per_ch,
                               m_cfg.dies_per_channel, m_cfg.banks_per_channel,
                               m_cfg.planes_per_bank, m_cfg.tsv_buses_per_channel);
      ch.link_spec = lspec;
      ch.raw_bytes_per_ns = lspec.raw_bw_gbps;  // 1 GB/s == 1 B/ns
      ch.tx_free_ns = 0.0;
      ch.rx_free_ns = 0.0;
      uint32_t ntsv = m_cfg.tsv_buses_per_channel;
      ch.tsv_free_ns.assign(ntsv, 0.0);
      ch.tsv_bytes_per_ns = m_cfg.tsv_bw_gbps_per_bus;
      ch.zone_map.resize(std::max(1u, m_cfg.zones_per_channel));
      for (uint32_t z = 0; z < ch.zone_map.size(); ++z) ch.zone_map[z] = z;
      ch.planes.resize(units_per_ch);
    }
  }

  void push_event(double time_ns, EventKind kind, uint64_t id, uint32_t ch, uint32_t plane) {
    m_eq.push(Event{time_ns, ++m_seq, kind, id, ch, plane});
  }

  void advance_clock(double new_ns) {
    if (new_ns <= m_now_ns) return;
    if (m_thermal.enabled()) {
      double dt = new_ns - m_last_thermal_ns;
      if (dt >= m_cfg.thermal_poll_ns) {
        m_thermal.advance_ns(dt);
        m_last_thermal_ns = new_ns;
        try_release_deferred_admits();
      }
    }
    m_now_ns = new_ns;
  }

  void schedule_thermal_wake_if_needed() {
    if (!m_thermal.enabled() || m_thermal_wake_scheduled) return;
    if (m_thermal.axi_ready_deasserted() && !m_deferred_admits.empty()) {
      m_thermal_wake_scheduled = true;
      push_event(m_now_ns + m_cfg.thermal_poll_ns, EventKind::THERMAL_WAKE, 0, 0, 0);
    }
  }

  void try_release_deferred_admits() {
    if (m_deferred_admits.empty()) return;
    if (m_thermal.axi_ready_deasserted()) {
      schedule_thermal_wake_if_needed();
      return;
    }
    auto pending = std::move(m_deferred_admits);
    m_deferred_admits.clear();
    for (auto &txn : pending) {
      admit_txn(txn);
    }
  }

  double reserve_tx(ChannelState &ch, double start_ns, uint32_t payload_bytes, uint32_t hdr_bytes) {
    if (ch.raw_bytes_per_ns <= 0.0) return start_ns;
    double wire = hbf_aou_wire_bytes(ch.link_spec, payload_bytes, hdr_bytes);
    if (wire <= 0.0) return start_ns;
    double s = std::max(start_ns, ch.tx_free_ns);
    double fin = s + wire / ch.raw_bytes_per_ns;
    ch.tx_free_ns = fin;
    m_thermal.record_ucie_wire_bytes((unsigned)std::llround(wire));
    return fin;
  }

  double reserve_rx(ChannelState &ch, double start_ns, uint32_t payload_bytes, uint32_t hdr_bytes) {
    if (ch.raw_bytes_per_ns <= 0.0) return start_ns;
    double wire = hbf_aou_wire_bytes(ch.link_spec, payload_bytes, hdr_bytes);
    if (wire <= 0.0) return start_ns;
    double s = std::max(start_ns, ch.rx_free_ns);
    double fin = s + wire / ch.raw_bytes_per_ns;
    ch.rx_free_ns = fin;
    m_thermal.record_ucie_wire_bytes((unsigned)std::llround(wire));
    return fin;
  }

  double reserve_tsv(ChannelState &ch, uint32_t local_plane, double start_ns, uint32_t bytes) {
    if (ch.tsv_free_ns.empty() || ch.tsv_bytes_per_ns <= 0.0 || bytes == 0) return start_ns;
    hbf_plane_loc_t loc = ch.topo.decode_local_unit(local_plane);
    uint32_t bus = loc.tsv_bus_id % (uint32_t)ch.tsv_free_ns.size();
    double s = std::max(start_ns, ch.tsv_free_ns[bus]);
    double fin = s + (double)bytes / ch.tsv_bytes_per_ns;
    ch.tsv_free_ns[bus] = fin;
    return fin;
  }

  void map_address(uint64_t byte_addr, uint32_t *out_ch, uint32_t *out_local_plane,
                   uint64_t *out_global_page, uint64_t *out_block_key) const {
    uint64_t gpage = byte_addr / std::max(1u, m_cfg.page_bytes);
    uint32_t nch = (uint32_t)m_channels.size();
    uint32_t ch_id = 0;
    uint64_t local_page = gpage;
    if (nch > 1) {
      if (m_cfg.channel_map_mode == 1) {
        uint64_t ppch = (uint64_t)m_cfg.zones_per_channel * m_cfg.pages_per_zone;
        ch_id = (uint32_t)std::min<uint64_t>(nch - 1, gpage / std::max<uint64_t>(1, ppch));
        local_page = gpage % std::max<uint64_t>(1, ppch);
      } else {
        ch_id = (uint32_t)(gpage % nch);
        local_page = gpage / nch;
      }
    }
    // OCP Zone-level O(1) SRAM lookup: upper bits -> zone_map[lz], lower bits unchanged!
    uint64_t ppz = std::max<uint64_t>(1, m_cfg.pages_per_zone);
    uint32_t lzone = (uint32_t)((local_page / ppz) % m_channels[ch_id].zone_map.size());
    uint64_t in_zone_page = local_page % ppz;
    uint32_t pzone = m_channels[ch_id].zone_map[lzone];
    uint64_t phys_local_dlu = (uint64_t)pzone * ppz + in_zone_page;
    uint32_t local_plane = m_channels[ch_id].topo.local_unit_of_dlu(phys_local_dlu);
    uint64_t blk = phys_local_dlu / std::max(1u, m_cfg.pages_per_block);

    *out_ch = ch_id;
    *out_local_plane = local_plane;
    *out_global_page = gpage;
    *out_block_key = ((uint64_t)(ch_id * 1024u + local_plane) << 32) | (blk & 0xffffffffull);
  }

  void dispatch_event(const Event &ev) {
    m_events_processed++;
    switch (ev.kind) {
      case EventKind::ARRIVAL: {
        auto it = m_txns.find(ev.id);
        if (it == m_txns.end()) return;
        auto txn = it->second;
        if (m_thermal.axi_ready_deasserted()) {
          m_severe_axi_halts++;
          m_deferred_admits.push_back(txn);
          schedule_thermal_wake_if_needed();
          return;
        }
        admit_txn(txn);
        break;
      }
      case EventKind::PLANE_DONE: {
        on_plane_done(ev.ch, ev.plane, ev.id);
        break;
      }
      case EventKind::COMPLETION: {
        auto it = m_txns.find(ev.id);
        if (it == m_txns.end()) return;
        auto txn = it->second;
        finalize_txn(txn);
        m_txns.erase(it);
        break;
      }
      case EventKind::THERMAL_WAKE: {
        m_thermal_wake_scheduled = false;
        if (m_thermal.enabled()) {
          double dt = m_now_ns - m_last_thermal_ns;
          if (dt > 0.0) {
            m_thermal.advance_ns(dt);
            m_last_thermal_ns = m_now_ns;
          }
          try_release_deferred_admits();
        }
        break;
      }
      case EventKind::WB_TIMEOUT: {
        auto &wb_map = m_channels[ev.ch].write_buffers;
        auto wit = wb_map.find(ev.id);
        if (wit != wb_map.end() && wit->second.timeout_gen == ev.plane) {
          flush_write_buffer(ev.ch, ev.id);
        }
        break;
      }
      case EventKind::SUSPEND_ELIGIBLE: {
        PlaneState &pl = m_channels[ev.ch].planes[ev.plane];
        pl.suspend_timer_armed = false;
        if (pl.active_gen == ev.id) {
          try_schedule_plane(ev.ch, ev.plane);
        }
        break;
      }
    }
  }

  void admit_txn(const std::shared_ptr<Txn> &txn) {
    txn->stages.admit_ns = m_now_ns;
    map_address(txn->req.addr, &txn->channel_id, &txn->local_plane,
                &txn->global_page, &txn->phys_block_key);
    ChannelState &ch = m_channels[txn->channel_id];

    if (txn->req.op == OpType::WRITE) {
      // TX write data over UCIe-A
      txn->stages.tx_done_ns = reserve_tx(ch, m_now_ns, txn->req.bytes, 1);
      if (m_cfg.write_aggregation_enabled && txn->req.bytes < m_cfg.page_bytes) {
        auto &wb = ch.write_buffers[txn->global_page];
        if (wb.txns.empty()) {
          wb.page_id = txn->global_page;
          wb.covered_bytes = 0;
          wb.byte_mask.assign(64, 0);
          wb.first_arrival_ns = m_now_ns;
          wb.timeout_gen = ++m_seq;
          push_event(m_now_ns + m_cfg.write_agg_timeout_ns,
                     EventKind::WB_TIMEOUT, txn->global_page,
                     txn->channel_id, (uint32_t)(wb.timeout_gen & 0xffffffffu));
        }
        uint32_t off = (uint32_t)(txn->req.addr % m_cfg.page_bytes);
        uint32_t c0 = off / 64;
        uint32_t c1 = std::min<uint32_t>(64, (off + txn->req.bytes + 63) / 64);
        for (uint32_t c = c0; c < c1; ++c) {
          if (wb.byte_mask[c] == 0) {
            wb.byte_mask[c] = 1;
            wb.covered_bytes += 64;
          }
        }
        wb.txns.push_back(txn);
        if (wb.covered_bytes >= m_cfg.page_bytes) {
          flush_write_buffer(txn->channel_id, txn->global_page);
        }
        return;
      }
      // Full-page write directly enters plane write queue
      ch.outstanding_writes++;
      ch.planes[txn->local_plane].write_q.push(txn);
      try_schedule_plane(txn->channel_id, txn->local_plane);
      return;
    }

    // READ path: check open write buffer (OCP §5.4.3 Pending Write Forwarding)
    auto wit = ch.write_buffers.find(txn->global_page);
    if (wit != ch.write_buffers.end() && m_cfg.pending_write_forwarding) {
      uint32_t off = (uint32_t)(txn->req.addr % m_cfg.page_bytes);
      uint32_t c0 = off / 64;
      uint32_t c1 = std::min<uint32_t>(64, (off + txn->req.bytes + 63) / 64);
      bool covered = (c1 > c0);
      for (uint32_t c = c0; c < c1; ++c) {
        if (wit->second.byte_mask[c] == 0) { covered = false; break; }
      }
      txn->status = covered ? ReqStatus::FORWARDED_HIT : ReqStatus::MISSING_FRAG_0xA;
      if (covered) m_forward_hits++; else m_missing_0xA++;
      txn->stages.tx_done_ns = reserve_tx(ch, m_now_ns, 0, 8);
      double rx_start = txn->stages.tx_done_ns + m_cfg.t_cmd_decode_ns;
      double done = covered ? reserve_rx(ch, rx_start, txn->req.bytes, 5) : rx_start;
      txn->stages.complete_ns = done;
      push_event(done, EventKind::COMPLETION, txn->req.req_id, txn->channel_id, txn->local_plane);
      return;
    }

    // Standard READ path: TX AR command -> Base Die decode -> Latch check / Plane sensing
    txn->stages.tx_done_ns = reserve_tx(ch, m_now_ns, 0, 8);
    PlaneState &pl = ch.planes[txn->local_plane];

    // Fast path 1: hit in Plane's Dual Page Latch (VALID) -> 181 ns bypass!
    if (m_cfg.enable_dual_latch && pl.latch_contains(txn->global_page) && pl.state == PlaneState::IDLE) {
      txn->latch_hit = true;
      m_latch_hits++;
      double ready = std::max(m_now_ns, txn->stages.tx_done_ns) + m_cfg.t_latch_hit_ns;
      txn->stages.plane_start_ns = m_now_ns;
      txn->stages.sense_or_prog_done_ns = ready;
      txn->stages.tsv_done_ns = ready;
      txn->stages.ecc_done_ns = ready;
      double done = reserve_rx(ch, ready, txn->req.bytes, 5);
      txn->stages.complete_ns = done;
      push_event(done, EventKind::COMPLETION, txn->req.req_id, txn->channel_id, txn->local_plane);
      return;
    }

    // Fast path 2: in-flight page read coalescing (MSHR / Latch SENSING hit for demand reads)
    constexpr uint64_t kSpeculativeStagingTag = 0x57A6E00000000001ull;
    if (m_cfg.enable_dual_latch && txn->req.user_tag != kSpeculativeStagingTag) {
      auto pit = pl.inflight_read_pages.find(txn->global_page);
      if (pit != pl.inflight_read_pages.end()) {
        txn->latch_hit = true;
        m_latch_hits++;
        pit->second->coalesced_reads.push_back(txn);
        return;
      }
      pl.inflight_read_pages[txn->global_page] = txn;
    }

    ch.outstanding_reads++;
    pl.read_q.push(txn);
    try_schedule_plane(txn->channel_id, txn->local_plane);
  }

  void flush_write_buffer(uint32_t ch_id, uint64_t page_id) {
    ChannelState &ch = m_channels[ch_id];
    auto wit = ch.write_buffers.find(page_id);
    if (wit == ch.write_buffers.end() || wit->second.txns.empty()) return;
    auto primary = wit->second.txns.front();
    for (size_t i = 1; i < wit->second.txns.size(); ++i) {
      primary->coalesced_writes.push_back(wit->second.txns[i]);
    }
    ch.write_buffers.erase(wit);
    ch.outstanding_writes++;
    ch.planes[primary->local_plane].write_q.push(primary);
    try_schedule_plane(ch_id, primary->local_plane);
  }

  void try_schedule_plane(uint32_t ch_id, uint32_t local_plane) {
    ChannelState &ch = m_channels[ch_id];
    PlaneState &pl = ch.planes[local_plane];
    uint32_t eff_max = m_thermal.effective_max_active(m_cfg.max_active_planes_total);

    // Bounded Program Suspend: preempt an in-flight PROGRAM if a READ arrives
    if (pl.state == PlaneState::PROGRAMMING && !pl.read_q.empty() &&
        m_cfg.prog_suspend_enabled && pl.suspended_write == nullptr) {
      double elapsed = std::max(0.0, m_now_ns - pl.active_start_ns);
      if (pl.prog_uninterrupted_ns + elapsed >= m_cfg.min_prog_slice_ns &&
          pl.suspend_count < m_cfg.max_suspends_per_prog) {
        double prev_dur = (pl.suspended_rem_ns > 0.0) ? pl.suspended_rem_ns : m_cfg.t_prog_ns;
        double rem = std::max(1.0, prev_dur - elapsed);
        pl.suspended_write = pl.active;
        pl.suspended_rem_ns = rem;
        pl.prog_uninterrupted_ns = 0.0;
        pl.suspend_count++;
        pl.active = nullptr;
        pl.active_gen++;  // invalidates old PROGRAM PLANE_DONE event
        m_prog_suspends++;

        auto rtxn = pl.read_q.front();
        pl.read_q.pop();
        pl.state = PlaneState::READING;
        pl.active = rtxn;
        pl.active_start_ns = m_now_ns + m_cfg.t_susp_ns;
        rtxn->stages.plane_start_ns = pl.active_start_ns;
        double sense_dur = compute_read_sense_and_ecc(rtxn);
        double done = pl.active_start_ns + sense_dur;
        rtxn->stages.sense_or_prog_done_ns = done;
        push_event(done, EventKind::PLANE_DONE, pl.active_gen, ch_id, local_plane);
        return;
      } else if (pl.suspend_count < m_cfg.max_suspends_per_prog && !pl.suspend_timer_armed) {
        double wait_slice = m_cfg.min_prog_slice_ns - (pl.prog_uninterrupted_ns + elapsed);
        if (wait_slice > 0.0) {
          pl.suspend_timer_armed = true;
          push_event(m_now_ns + wait_slice, EventKind::SUSPEND_ELIGIBLE,
                     pl.active_gen, ch_id, local_plane);
        }
      }
    }

    if (pl.state != PlaneState::IDLE) return;
    if (m_active_planes >= eff_max) {
      if (!pl.in_waiting_list && (!pl.read_q.empty() || pl.suspended_write || !pl.write_q.empty())) {
        pl.in_waiting_list = true;
        m_waiting_planes.push(std::make_pair(ch_id, local_plane));
      }
      return;
    }

    // Priority: READ > resumed suspended WRITE > queued WRITE
    if (!pl.read_q.empty()) {
      auto rtxn = pl.read_q.front();
      pl.read_q.pop();
      pl.state = PlaneState::READING;
      pl.active = rtxn;
      pl.active_gen++;
      m_active_planes++;
      double start = std::max(m_now_ns, rtxn->stages.tx_done_ns + m_cfg.t_cmd_decode_ns);
      pl.active_start_ns = start;
      rtxn->stages.plane_start_ns = start;
      double sense_dur = compute_read_sense_and_ecc(rtxn);
      double done = start + sense_dur;
      rtxn->stages.sense_or_prog_done_ns = done;
      push_event(done, EventKind::PLANE_DONE, pl.active_gen, ch_id, local_plane);
    } else if (pl.suspended_write != nullptr) {
      auto wtxn = pl.suspended_write;
      pl.suspended_write = nullptr;
      pl.state = PlaneState::PROGRAMMING;
      pl.active = wtxn;
      pl.active_gen++;
      m_active_planes++;
      m_prog_resumes++;
      pl.active_start_ns = m_now_ns + m_cfg.t_res_ns;
      double done = pl.active_start_ns + pl.suspended_rem_ns;
      wtxn->stages.sense_or_prog_done_ns = done;
      push_event(done, EventKind::PLANE_DONE, pl.active_gen, ch_id, local_plane);
    } else if (!pl.write_q.empty()) {
      auto wtxn = pl.write_q.front();
      pl.write_q.pop();
      pl.state = PlaneState::PROGRAMMING;
      pl.active = wtxn;
      pl.active_gen++;
      pl.suspended_rem_ns = m_cfg.t_prog_ns;
      pl.prog_uninterrupted_ns = 0.0;
      pl.suspend_count = 0;
      m_active_planes++;
      double start = std::max(m_now_ns, wtxn->stages.tx_done_ns + m_cfg.t_cmd_decode_ns);
      pl.active_start_ns = start;
      wtxn->stages.plane_start_ns = start;
      double done = start + m_cfg.t_prog_ns;
      wtxn->stages.sense_or_prog_done_ns = done;
      push_event(done, EventKind::PLANE_DONE, pl.active_gen, ch_id, local_plane);
    }
  }

  double compute_read_sense_and_ecc(const std::shared_ptr<Txn> &rtxn) {
    double dur = m_cfg.t_r_ns;
    if (m_ecc.enabled()) {
      hbf_ecc_outcome_t eo = m_ecc.evaluate_read(
          rtxn->phys_block_key, m_cfg.page_bytes, m_thermal.temperature_c());
      rtxn->ldpc_level = (uint8_t)eo.ldpc_level;
      rtxn->extra_senses = eo.extra_sense_retries;
      rtxn->soft_steps = eo.ldpc_level > 0 ? eo.extra_sense_retries : 0;
      if (eo.uncorrectable) rtxn->status = ReqStatus::UECC_ERROR;
      dur += (double)eo.extra_sense_retries * m_cfg.t_r_ns;
      rtxn->stages.ecc_done_ns = (double)eo.decode_ticks;  // temp holder for decode dur
    } else {
      rtxn->stages.ecc_done_ns = 0.0;
    }
    return dur;
  }

  void on_plane_done(uint32_t ch_id, uint32_t local_plane, uint64_t gen) {
    ChannelState &ch = m_channels[ch_id];
    PlaneState &pl = ch.planes[local_plane];
    if (pl.active == nullptr || pl.active_gen != gen) return;  // stale suspended event

    auto txn = pl.active;
    pl.active = nullptr;
    bool was_read = (pl.state == PlaneState::READING);
    pl.state = PlaneState::IDLE;
    if (m_active_planes > 0) m_active_planes--;

    if (was_read) {
      auto pit = pl.inflight_read_pages.find(txn->global_page);
      if (pit != pl.inflight_read_pages.end() && pit->second == txn) {
        pl.inflight_read_pages.erase(pit);
      }
      if (m_cfg.enable_dual_latch) pl.latch_install(txn->global_page);
      uint32_t tsv_bytes = m_ecc.enabled()
                               ? (m_cfg.page_bytes + m_cfg.ecc.oob_bytes_per_page)
                               : m_cfg.page_bytes;
      double tsv_done = reserve_tsv(ch, local_plane, m_now_ns, tsv_bytes);
      double dec_dur = txn->stages.ecc_done_ns;
      double ecc_done = tsv_done + dec_dur;
      txn->stages.tsv_done_ns = tsv_done;
      txn->stages.ecc_done_ns = ecc_done;
      m_thermal.record_read_page(txn->extra_senses, txn->soft_steps);

      double rx_done = reserve_rx(ch, ecc_done, txn->req.bytes, 5);
      txn->stages.complete_ns = rx_done;
      if (ch.outstanding_reads > 0) ch.outstanding_reads--;
      push_event(rx_done, EventKind::COMPLETION, txn->req.req_id, ch_id, local_plane);
      for (auto &sub : txn->coalesced_reads) {
        sub->stages.plane_start_ns = txn->stages.plane_start_ns;
        sub->stages.sense_or_prog_done_ns = txn->stages.sense_or_prog_done_ns;
        sub->stages.tsv_done_ns = tsv_done;
        sub->stages.ecc_done_ns = ecc_done;
        double sub_rx = reserve_rx(ch, ecc_done, sub->req.bytes, 5);
        sub->stages.complete_ns = sub_rx;
        push_event(sub_rx, EventKind::COMPLETION, sub->req.req_id, ch_id, local_plane);
      }
    } else {
      // Non-posted WRITE completion
      pl.latch_invalidate(txn->global_page);
      pl.suspended_rem_ns = 0.0;
      pl.suspend_count = 0;
      m_thermal.record_program_page();
      double b_done = reserve_rx(ch, m_now_ns, 0, 4);  // AXI B-channel non-posted ack
      txn->stages.tsv_done_ns = m_now_ns;
      txn->stages.ecc_done_ns = m_now_ns;
      txn->stages.complete_ns = b_done;
      if (ch.outstanding_writes > 0) ch.outstanding_writes--;
      push_event(b_done, EventKind::COMPLETION, txn->req.req_id, ch_id, local_plane);
      for (auto &sub : txn->coalesced_writes) {
        sub->stages = txn->stages;
        sub->stages.enqueue_ns = sub->req.arrival_ns;
        push_event(b_done, EventKind::COMPLETION, sub->req.req_id, ch_id, local_plane);
      }
    }

    // Immediately schedule next waiting op (or resume suspended write) on this plane,
    // and wake any other power-throttled plane waiting for an active slot.
    try_schedule_plane(ch_id, local_plane);
    drain_waiting_planes();
  }

  void drain_waiting_planes() {
    uint32_t eff_max = m_thermal.effective_max_active(m_cfg.max_active_planes_total);
    while (m_active_planes < eff_max && !m_waiting_planes.empty()) {
      auto cp = m_waiting_planes.front();
      m_waiting_planes.pop();
      m_channels[cp.first].planes[cp.second].in_waiting_list = false;
      try_schedule_plane(cp.first, cp.second);
    }
  }

  void finalize_txn(const std::shared_ptr<Txn> &txn) {
    double lat = std::max(0.0, txn->stages.complete_ns - txn->req.arrival_ns);
    if (txn->req.op == OpType::READ) {
      m_total_reads++;
      m_total_read_bytes += txn->req.bytes;
      m_read_lats.push_back(lat);
      if (txn->status == ReqStatus::OK && !txn->latch_hit) {
        m_sum_stage_admit_ns += std::max(0.0, txn->stages.admit_ns - txn->stages.enqueue_ns);
        m_sum_stage_queue_ns += std::max(0.0, txn->stages.plane_start_ns - txn->stages.admit_ns);
        m_sum_stage_sense_ns += std::max(0.0, txn->stages.sense_or_prog_done_ns - txn->stages.plane_start_ns);
        m_sum_stage_tsv_ns += std::max(0.0, txn->stages.tsv_done_ns - txn->stages.sense_or_prog_done_ns);
        m_sum_stage_ecc_ns += std::max(0.0, txn->stages.ecc_done_ns - txn->stages.tsv_done_ns);
        m_sum_stage_ucie_rx_ns += std::max(0.0, txn->stages.complete_ns - txn->stages.ecc_done_ns);
      }
    } else {
      m_total_writes++;
      m_total_write_bytes += txn->req.bytes;
      m_write_lats.push_back(lat);
    }

    if (txn->cb) {
      Completion c = {};
      c.req_id = txn->req.req_id;
      c.addr = txn->req.addr;
      c.bytes = txn->req.bytes;
      c.op = txn->req.op;
      c.status = txn->status;
      c.latch_hit = txn->latch_hit;
      c.ldpc_level = txn->ldpc_level;
      c.channel_id = txn->channel_id;
      c.plane_id = txn->local_plane;
      c.arrival_ns = txn->req.arrival_ns;
      c.complete_ns = txn->stages.complete_ns;
      c.stages = txn->stages;
      c.user_tag = txn->req.user_tag;
      txn->cb(c);
    }
  }

  DeviceConfig m_cfg;
  double m_now_ns = 0.0;
  double m_last_thermal_ns = 0.0;
  uint64_t m_seq = 0;
  uint64_t m_next_req_id = 0;
  uint32_t m_active_planes = 0;
  bool m_thermal_wake_scheduled = false;

  std::priority_queue<Event, std::vector<Event>, std::greater<Event>> m_eq;
  std::unordered_map<uint64_t, std::shared_ptr<Txn>> m_txns;
  std::vector<std::shared_ptr<Txn>> m_deferred_admits;
  std::queue<std::pair<uint32_t, uint32_t>> m_waiting_planes;
  std::vector<ChannelState> m_channels;

  hbf_ecc_model_t m_ecc;
  hbf_thermal_model_t m_thermal;

  std::vector<double> m_read_lats;
  std::vector<double> m_write_lats;
  uint64_t m_total_reads = 0;
  uint64_t m_total_writes = 0;
  uint64_t m_total_read_bytes = 0;
  uint64_t m_total_write_bytes = 0;
  uint64_t m_latch_hits = 0;
  uint64_t m_forward_hits = 0;
  uint64_t m_missing_0xA = 0;
  uint64_t m_prog_suspends = 0;
  uint64_t m_prog_resumes = 0;
  uint64_t m_zone_swaps = 0;
  uint64_t m_events_processed = 0;
  uint64_t m_severe_axi_halts = 0;

  double m_sum_stage_admit_ns = 0.0;
  double m_sum_stage_queue_ns = 0.0;
  double m_sum_stage_sense_ns = 0.0;
  double m_sum_stage_tsv_ns = 0.0;
  double m_sum_stage_ecc_ns = 0.0;
  double m_sum_stage_ucie_rx_ns = 0.0;
};

}  // namespace libhbf

#endif  // HBF_LIBHBF_H
