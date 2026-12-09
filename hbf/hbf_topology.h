// HBF v0.5.0: OCP HBF v0.7.0 Physical Hierarchy & Core TSV Bus Arbitration
//
// Models the explicit physical structure below a host channel:
//   Channel -> Core TSV Bus -> Die -> Bank -> Independent Plane -> Dual Latches
//
// Legacy compatibility: when planes_per_bank == 0, maps cleanly to a flat
// array of scheduling units (1 die, N banks, 1 plane/bank, TSV disabled) so
// v0.4 configurations remain reproducible.

#ifndef HBF_TOPOLOGY_H
#define HBF_TOPOLOGY_H

#include <cmath>
#include <vector>

struct hbf_plane_loc_t {
  unsigned channel_id;
  unsigned die_id;
  unsigned bank_id;
  unsigned plane_id;
  unsigned tsv_bus_id;
  unsigned local_unit_id;
  unsigned global_unit_id;
};

class hbf_topology_t {
 public:
  hbf_topology_t()
      : m_channel_id(0),
        m_first_unit(0),
        m_num_units(1),
        m_dies_per_channel(1),
        m_banks_per_channel(1),
        m_planes_per_bank(1),
        m_tsv_buses(0),
        m_hierarchical(false) {}

  hbf_topology_t(unsigned channel_id, unsigned first_unit, unsigned num_units,
                 unsigned dies_per_channel, unsigned banks_per_channel,
                 unsigned planes_per_bank, unsigned tsv_buses)
      : m_channel_id(channel_id),
        m_first_unit(first_unit),
        m_num_units(num_units > 0 ? num_units : 1),
        m_tsv_buses(tsv_buses),
        m_hierarchical(planes_per_bank > 0) {
    if (m_hierarchical) {
      m_banks_per_channel = banks_per_channel > 0 ? banks_per_channel : 16;
      m_planes_per_bank = planes_per_bank;
      m_dies_per_channel = dies_per_channel > 0 ? dies_per_channel : 4;
      if (m_dies_per_channel > m_banks_per_channel)
        m_dies_per_channel = m_banks_per_channel;
    } else {
      m_dies_per_channel = 1;
      m_banks_per_channel = m_num_units;
      m_planes_per_bank = 1;
    }
  }

  bool is_hierarchical() const { return m_hierarchical; }
  unsigned dies_per_channel() const { return m_dies_per_channel; }
  unsigned banks_per_channel() const { return m_banks_per_channel; }
  unsigned planes_per_bank() const { return m_planes_per_bank; }
  unsigned num_units() const { return m_num_units; }
  unsigned tsv_buses() const { return m_tsv_buses; }

  // OCP §4.6 DLU striping:
  //   bank  = local_dlu % banks_per_channel
  //   plane = (local_dlu / banks_per_channel) % planes_per_bank
  //   local_unit = bank * planes_per_bank + plane
  // Consecutive 4 KiB DLUs spread across all banks first, then across all
  // independent planes inside each bank.
  unsigned local_unit_of_dlu(unsigned long long local_dlu) const {
    if (!m_hierarchical) {
      return (unsigned)(local_dlu % m_num_units);
    }
    unsigned bank = (unsigned)(local_dlu % m_banks_per_channel);
    unsigned plane =
        (unsigned)((local_dlu / m_banks_per_channel) % m_planes_per_bank);
    unsigned idx = bank * m_planes_per_bank + plane;
    return idx % m_num_units;
  }

  hbf_plane_loc_t decode_local_unit(unsigned local_unit) const {
    hbf_plane_loc_t loc = {};
    loc.channel_id = m_channel_id;
    loc.local_unit_id = local_unit % m_num_units;
    loc.global_unit_id = m_first_unit + loc.local_unit_id;
    if (m_hierarchical) {
      loc.bank_id = (loc.local_unit_id / m_planes_per_bank) % m_banks_per_channel;
      loc.plane_id = loc.local_unit_id % m_planes_per_bank;
      unsigned banks_per_die = m_banks_per_channel / m_dies_per_channel;
      if (banks_per_die == 0) banks_per_die = 1;
      loc.die_id = (loc.bank_id / banks_per_die) % m_dies_per_channel;
    } else {
      loc.bank_id = loc.local_unit_id;
      loc.plane_id = 0;
      loc.die_id = 0;
    }
    loc.tsv_bus_id = m_tsv_buses > 0 ? (loc.bank_id % m_tsv_buses) : 0;
    return loc;
  }

  hbf_plane_loc_t decode_global_unit(unsigned global_unit) const {
    unsigned local =
        global_unit >= m_first_unit ? (global_unit - m_first_unit) : 0;
    return decode_local_unit(local);
  }

 private:
  unsigned m_channel_id;
  unsigned m_first_unit;
  unsigned m_num_units;
  unsigned m_dies_per_channel;
  unsigned m_banks_per_channel;
  unsigned m_planes_per_bank;
  unsigned m_tsv_buses;
  bool m_hierarchical;
};

// FIFO serialization model for Core TSV data channels connecting NAND dies
// to the Base Die within one host channel.
class hbf_tsv_arbiter_t {
 public:
  hbf_tsv_arbiter_t()
      : n_transfers(0),
        n_bytes(0),
        n_wait_ticks(0),
        n_contended_transfers(0),
        m_bw_bytes_per_tick(0.0) {}

  void configure(unsigned num_buses, double bw_bytes_per_tick) {
    m_bw_bytes_per_tick = bw_bytes_per_tick;
    m_bus_free_tick.assign(num_buses, 0.0);
  }

  bool enabled() const {
    return !m_bus_free_tick.empty() && m_bw_bytes_per_tick > 0.0;
  }
  unsigned num_buses() const { return (unsigned)m_bus_free_tick.size(); }

  // Reserve a Core TSV bus for `bytes` starting no earlier than `arrival_tick`.
  // Returns the completion tick (ceiling to integer tick) and accumulates wait
  // statistics when concurrent planes behind the same TSV collide.
  unsigned long long reserve(unsigned bus_id, unsigned long long arrival_tick,
                             unsigned bytes) {
    if (!enabled() || bytes == 0) return arrival_tick;
    unsigned idx = bus_id % m_bus_free_tick.size();
    double start = (double)arrival_tick;
    if (m_bus_free_tick[idx] > start) {
      double wait = m_bus_free_tick[idx] - start;
      n_wait_ticks += (unsigned long long)std::llround(wait);
      n_contended_transfers++;
      start = m_bus_free_tick[idx];
    }
    double dur = (double)bytes / m_bw_bytes_per_tick;
    double finish = start + dur;
    m_bus_free_tick[idx] = finish;
    n_transfers++;
    n_bytes += bytes;
    return (unsigned long long)std::ceil(finish);
  }

  unsigned long long n_transfers;
  unsigned long long n_bytes;
  unsigned long long n_wait_ticks;
  unsigned long long n_contended_transfers;

 private:
  double m_bw_bytes_per_tick;
  std::vector<double> m_bus_free_tick;
};

#endif  // HBF_TOPOLOGY_H
