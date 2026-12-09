// HBF Phase 3 -> v0.5.0: OCP HBF v0.7.0 Host Channel Model
//
// OCP HBF v0.7.0 §4.3/§4.5: each HBF stack exposes up to 16 independent host
// channels (UCIe-A x64 + AoU links). Each channel owns a fixed set of NAND
// dies/banks/planes, Core TSV buses, full-duplex TX/RX UCIe link state, and
// per-channel MOCS command credits & outstanding write counters.

#ifndef HBF_CHANNEL_H
#define HBF_CHANNEL_H

#include "hbf_link.h"
#include "hbf_topology.h"

class hbf_channel_t {
 public:
  // Legacy v0.4 constructor preserved for backward compatibility.
  hbf_channel_t(unsigned id, unsigned first_subarray, unsigned num_subarrays,
                double bw_bytes_per_tick)
      : m_id(id),
        m_first_subarray(first_subarray),
        m_num_subarrays(num_subarrays),
        m_bw_bytes_per_tick(bw_bytes_per_tick),
        m_topology(id, first_subarray, num_subarrays, 1, num_subarrays, 0, 0) {
    hbf_ucie_spec_t legacy_spec =
        hbf_make_ucie_spec(0, bw_bytes_per_tick, 4, 10);
    // Use 1000 MHz scale so raw_bytes_per_tick == legacy_spec.raw_bw_gbps.
    m_link.configure(legacy_spec, 1000.0);
    init_stats();
  }

  // v0.5.0 OCP-aware constructor with full physical hierarchy, Core TSV buses,
  // and full-duplex UCIe/AoU speed-grade link.
  hbf_channel_t(unsigned id, unsigned first_subarray, unsigned num_subarrays,
                const hbf_ucie_spec_t &link_spec, double dram_freq_mhz,
                unsigned dies_per_channel, unsigned banks_per_channel,
                unsigned planes_per_bank, unsigned tsv_buses,
                double tsv_bw_gbps)
      : m_id(id),
        m_first_subarray(first_subarray),
        m_num_subarrays(num_subarrays),
        m_bw_bytes_per_tick(link_spec.user_bw_gbps * 1000.0 /
                            (dram_freq_mhz > 0.0 ? dram_freq_mhz : 1000.0)),
        m_topology(id, first_subarray, num_subarrays, dies_per_channel,
                   banks_per_channel, planes_per_bank, tsv_buses) {
    m_link.configure(link_spec, dram_freq_mhz);
    if (tsv_buses > 0 && tsv_bw_gbps > 0.0) {
      double freq = dram_freq_mhz > 0.0 ? dram_freq_mhz : 1000.0;
      m_tsv.configure(tsv_buses, tsv_bw_gbps * 1000.0 / freq);
    }
    init_stats();
  }

  unsigned get_id() const { return m_id; }
  unsigned get_first_subarray() const { return m_first_subarray; }
  unsigned get_num_subarrays() const { return m_num_subarrays; }

  const hbf_topology_t &topology() const { return m_topology; }
  hbf_ucie_link_t &link() { return m_link; }
  const hbf_ucie_link_t &link() const { return m_link; }
  hbf_tsv_arbiter_t &tsv() { return m_tsv; }
  const hbf_tsv_arbiter_t &tsv() const { return m_tsv; }

  // ── NAND resource affinity ───────────────────────────────────────────
  bool owns_subarray(unsigned subarray_id) const {
    return subarray_id >= m_first_subarray &&
           subarray_id < m_first_subarray + m_num_subarrays;
  }

  // Map a channel-local 4 KiB DLU index to a global plane/sub-array id.
  unsigned subarray_of_local(unsigned long long local_idx) const {
    return m_first_subarray + m_topology.local_unit_of_dlu(local_idx);
  }

  hbf_plane_loc_t decode_plane(unsigned global_subarray_id) const {
    return m_topology.decode_global_unit(global_subarray_id);
  }

  // ── Full-duplex UCIe/AoU transfer credits ────────────────────────────
  // Legacy RX credit entry point (payload bytes, 5B R header in SG mode).
  bool try_consume_credit(double bytes) {
    return m_link.try_consume_rx((unsigned)bytes, 5);
  }
  bool try_consume_rx_credit(unsigned payload_bytes, unsigned header_bytes = 5) {
    return m_link.try_consume_rx(payload_bytes, header_bytes);
  }
  bool try_consume_tx_credit(unsigned payload_bytes, unsigned header_bytes = 1) {
    return m_link.try_consume_tx(payload_bytes, header_bytes);
  }
  void replenish_credit() { m_link.replenish_tick(); }

  // ── Core TSV data transfer arbitration ───────────────────────────────
  unsigned long long reserve_tsv(unsigned global_subarray_id,
                                 unsigned long long arrival_tick,
                                 unsigned bytes) {
    if (!m_tsv.enabled()) return arrival_tick;
    hbf_plane_loc_t loc = m_topology.decode_global_unit(global_subarray_id);
    return m_tsv.reserve(loc.tsv_bus_id, arrival_tick, bytes);
  }

  // ── Per-channel MOCS & outstanding-write limits (OCP §5.2 / §5.4.1.7) ─
  bool can_accept_write(unsigned max_outstanding_writes) const {
    return n_outstanding_writes < max_outstanding_writes;
  }
  bool can_accept_mocs(unsigned max_mocs_credits) const {
    return max_mocs_credits == 0 || n_outstanding_cmds < max_mocs_credits;
  }

  // Statistics
  unsigned long long n_requests;
  unsigned long long n_page_reads;
  unsigned long long n_page_programs;
  unsigned long long n_block_erases;
  unsigned n_outstanding_writes;
  unsigned n_outstanding_cmds;
  unsigned long long n_writes_deferred;
  unsigned long long n_mocs_stalls;
  unsigned long long n_transfer_stall_ticks;
  unsigned long long n_tx_stall_ticks;
  unsigned long long n_active_ticks;
  unsigned long long n_transfer_bytes;
  unsigned long long n_tx_bytes;

 private:
  void init_stats() {
    n_requests = 0;
    n_page_reads = 0;
    n_page_programs = 0;
    n_block_erases = 0;
    n_outstanding_writes = 0;
    n_outstanding_cmds = 0;
    n_writes_deferred = 0;
    n_mocs_stalls = 0;
    n_transfer_stall_ticks = 0;
    n_tx_stall_ticks = 0;
    n_active_ticks = 0;
    n_transfer_bytes = 0;
    n_tx_bytes = 0;
  }

  unsigned m_id;
  unsigned m_first_subarray;
  unsigned m_num_subarrays;
  double m_bw_bytes_per_tick;
  hbf_topology_t m_topology;
  hbf_ucie_link_t m_link;
  hbf_tsv_arbiter_t m_tsv;
};

#endif  // HBF_CHANNEL_H
