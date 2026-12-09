// HBF v0.5.0: Native Full-Duplex UCIe-A x64 / AXI-over-UCIe (AoU) Link Model
//
// Grounded directly in OCP HBF v0.7.0 §4.2 (Speed Grades Table 2) and §5.1
// (Format-6 256-byte flit framing and virtual AXI port arithmetic).
//
// Models independent full-duplex TX (Host -> Device: AR/AW/W) and RX
// (Device -> Host: R/B) bandwidth metering with protocol framing efficiency,
// per-port rate caps, and OCP configuration rule validation.

#ifndef HBF_LINK_H
#define HBF_LINK_H

#include <cmath>
#include <string>

struct hbf_ucie_spec_t {
  unsigned speed_grade;          // 0=custom legacy, 1=SG1, 2=SG2, 3=SG3
  unsigned axi_ports;            // 1, 2, or 4 virtual AXI ports per channel
  unsigned link_overhead_bytes;  // Link-layer control budget (10->192B/flit 75.0%, 15->188B/flit 73.4%)
  unsigned flit_payload_bytes;   // Usable AXI payload bytes per 256B Format-6 flit
  unsigned packing_granule;      // AoU packing granule in bytes (default 16)
  double raw_bw_gbps;            // Raw mainband rate per direction per channel (GB/s)
  double user_bw_gbps;           // Nominal OCP user bandwidth per direction (GB/s)
  double flit_efficiency;        // flit_payload_bytes / 256.0
  unsigned max_ocp_channels;     // OCP Table 2 max modules per cube (SG1: 8, SG2/3: 16)
};

static inline hbf_ucie_spec_t hbf_make_ucie_spec(unsigned speed_grade,
                                                 double legacy_bw_gbps,
                                                 unsigned axi_ports,
                                                 unsigned link_overhead_bytes) {
  hbf_ucie_spec_t s = {};
  s.speed_grade = speed_grade;
  s.axi_ports = (axi_ports == 1 || axi_ports == 2 || axi_ports == 4) ? axi_ports : 4;
  s.link_overhead_bytes = link_overhead_bytes == 0 ? 10 : link_overhead_bytes;
  s.packing_granule = 16;

  // OCP HBF v0.7.0 Format-6 256B flit usable AXI payload:
  //   Table 2 (75.0% efficiency, overhead=10): 192 B usable per 256 B flit
  //   §5.1.2  (73.4% efficiency, overhead=15): 188 B usable per 256 B flit
  if (s.link_overhead_bytes == 10) {
    s.flit_payload_bytes = 192;
  } else if (s.link_overhead_bytes == 15) {
    s.flit_payload_bytes = 188;
  } else if (s.link_overhead_bytes < 192) {
    int p = 202 - (int)s.link_overhead_bytes;
    if (p < 64) p = 64;
    if (p > 240) p = 240;
    s.flit_payload_bytes = (unsigned)p;
  } else {
    s.flit_payload_bytes = 192;
  }
  s.flit_efficiency = (double)s.flit_payload_bytes / 256.0;

  if (speed_grade == 1) {
    // SG1: 8 GT/s x 64 lanes = 64 GB/s raw -> 48 GB/s nominal user (75%)
    s.raw_bw_gbps = 64.0;
    s.max_ocp_channels = 8;
    s.user_bw_gbps = s.raw_bw_gbps * s.flit_efficiency;
  } else if (speed_grade == 2) {
    // SG2: 16 GT/s x 64 lanes = 128 GB/s raw -> 96 GB/s nominal user (75%)
    s.raw_bw_gbps = 128.0;
    s.max_ocp_channels = 16;
    s.user_bw_gbps = s.raw_bw_gbps * s.flit_efficiency;
  } else if (speed_grade == 3) {
    // SG3: 32 GT/s x 64 lanes = 256 GB/s raw -> 192 GB/s nominal user (75%)
    s.raw_bw_gbps = 256.0;
    s.max_ocp_channels = 16;
    s.user_bw_gbps = s.raw_bw_gbps * s.flit_efficiency;
  } else {
    // Legacy mode (speed_grade == 0): direct user bandwidth in GB/s
    s.raw_bw_gbps = legacy_bw_gbps;
    s.user_bw_gbps = legacy_bw_gbps;
    s.max_ocp_channels = 16;
    s.flit_payload_bytes = 256;
    s.flit_efficiency = 1.0;
  }
  return s;
}

// Convert an AXI message (payload bytes + header bytes) into wire bytes on the
// UCIe Format-6 mainband. In legacy mode (speed_grade == 0), wire bytes equal
// payload bytes so existing v0.4 calibration stays bit-exact.
static inline double hbf_aou_wire_bytes(const hbf_ucie_spec_t &spec,
                                        unsigned payload_bytes,
                                        unsigned header_bytes,
                                        double flit_error_prob = 0.0,
                                        unsigned replay_flits = 4) {
  if (spec.speed_grade == 0) return (double)payload_bytes;
  if (payload_bytes == 0 && header_bytes == 0) return 0.0;
  unsigned total = payload_bytes + header_bytes;
  unsigned g = spec.packing_granule > 0 ? spec.packing_granule : 16;
  unsigned packed = ((total + g - 1) / g) * g;
  double wire = (double)packed * (256.0 / (double)spec.flit_payload_bytes);
  if (flit_error_prob > 0.0) {
    wire *= (1.0 + (double)replay_flits * flit_error_prob);
  }
  return wire;
}

// Per-port bandwidth cap (OCP §5.1: each virtual AXI port gets raw_bw / N).
static inline double hbf_axi_port_raw_bw_gbps(const hbf_ucie_spec_t &spec) {
  return spec.raw_bw_gbps / (double)(spec.axi_ports > 0 ? spec.axi_ports : 1);
}

// OCP HBF v0.7.0 structural rule validation helper.
static inline bool hbf_validate_ocp_rules(unsigned speed_grade,
                                          unsigned num_channels,
                                          unsigned axi_ports,
                                          unsigned page_size,
                                          unsigned long long req_offset_in_page,
                                          unsigned req_bytes,
                                          std::string *violation) {
  if (violation != NULL) violation->clear();
  if (speed_grade > 3) {
    if (violation) *violation = "illegal OCP speed grade (must be 0..3)";
    return false;
  }
  if (axi_ports != 1 && axi_ports != 2 && axi_ports != 4) {
    if (violation) *violation = "illegal virtual AXI port count (must be 1, 2, or 4)";
    return false;
  }
  if (speed_grade == 1 && num_channels > 8) {
    if (violation) *violation = "SG1 exceeds OCP 8-channel module limit";
    return false;
  }
  if ((speed_grade == 2 || speed_grade == 3) && num_channels > 16) {
    if (violation) *violation = "SG2/SG3 exceeds OCP 16-channel module limit";
    return false;
  }
  if (page_size > 0 && req_offset_in_page + req_bytes > page_size) {
    if (violation) *violation = "request crosses 4 KiB page boundary (OCP §5.3)";
    return false;
  }
  return true;
}

// Full-duplex per-channel UCIe/AoU link metering (independent TX and RX).
class hbf_ucie_link_t {
 public:
  hbf_ucie_link_t()
      : n_tx_user_bytes(0),
        n_tx_wire_bytes(0),
        n_rx_user_bytes(0),
        n_rx_wire_bytes(0),
        n_tx_stall_ticks(0),
        n_rx_stall_ticks(0),
        m_raw_bytes_per_tick(0.0),
        m_tx_credit(0.0),
        m_rx_credit(0.0),
        m_max_credit(128.0),
        m_tx_free_tick(0.0),
        m_rx_free_tick(0.0) {
    m_spec = hbf_make_ucie_spec(0, 192.0, 4, 10);
  }

  void configure(const hbf_ucie_spec_t &spec, double dram_freq_mhz) {
    m_spec = spec;
    double freq = dram_freq_mhz > 0.0 ? dram_freq_mhz : 1000.0;
    m_raw_bytes_per_tick = spec.raw_bw_gbps * 1000.0 / freq;
    double min_burst = (spec.speed_grade > 0) ? 5500.0 : 128.0;
    m_max_credit =
        m_raw_bytes_per_tick > min_burst ? m_raw_bytes_per_tick : min_burst;
    m_tx_credit = 0.0;
    m_rx_credit = 0.0;
    m_tx_free_tick = 0.0;
    m_rx_free_tick = 0.0;
  }

  const hbf_ucie_spec_t &spec() const { return m_spec; }
  double raw_bytes_per_tick() const { return m_raw_bytes_per_tick; }

  void replenish_tick() {
    m_tx_credit += m_raw_bytes_per_tick;
    if (m_tx_credit > m_max_credit) m_tx_credit = m_max_credit;
    m_rx_credit += m_raw_bytes_per_tick;
    if (m_rx_credit > m_max_credit) m_rx_credit = m_max_credit;
  }

  // RX direction (Device -> Host): read data (R) or write completion (B)
  bool try_consume_rx(unsigned payload_bytes, unsigned header_bytes = 5) {
    double wire = hbf_aou_wire_bytes(m_spec, payload_bytes, header_bytes);
    if (wire <= 0.0) return true;
    if (wire > m_rx_credit) return false;
    m_rx_credit -= wire;
    n_rx_user_bytes += payload_bytes;
    n_rx_wire_bytes += (unsigned long long)std::llround(wire);
    return true;
  }

  // TX direction (Host -> Device): write data (W) or commands (AR/AW)
  bool try_consume_tx(unsigned payload_bytes, unsigned header_bytes = 1) {
    double wire = hbf_aou_wire_bytes(m_spec, payload_bytes, header_bytes);
    if (wire <= 0.0) return true;
    if (wire > m_tx_credit) return false;
    m_tx_credit -= wire;
    n_tx_user_bytes += payload_bytes;
    n_tx_wire_bytes += (unsigned long long)std::llround(wire);
    return true;
  }

  // Exact pipeline reservation for RX or TX serialization.
  unsigned long long reserve_rx(unsigned long long arrival_tick,
                                unsigned payload_bytes,
                                unsigned header_bytes = 5,
                                double flit_error_prob = 0.0) {
    if (m_raw_bytes_per_tick <= 0.0) return arrival_tick;
    double wire = hbf_aou_wire_bytes(m_spec, payload_bytes, header_bytes,
                                     flit_error_prob);
    if (wire <= 0.0) return arrival_tick;
    double start = (double)arrival_tick;
    if (m_rx_free_tick > start) {
      n_rx_stall_ticks += (unsigned long long)std::llround(m_rx_free_tick - start);
      start = m_rx_free_tick;
    }
    double finish = start + wire / m_raw_bytes_per_tick;
    m_rx_free_tick = finish;
    n_rx_user_bytes += payload_bytes;
    n_rx_wire_bytes += (unsigned long long)std::llround(wire);
    return (unsigned long long)std::ceil(finish);
  }

  unsigned long long reserve_tx(unsigned long long arrival_tick,
                                unsigned payload_bytes,
                                unsigned header_bytes = 1,
                                double flit_error_prob = 0.0) {
    if (m_raw_bytes_per_tick <= 0.0) return arrival_tick;
    double wire = hbf_aou_wire_bytes(m_spec, payload_bytes, header_bytes,
                                     flit_error_prob);
    if (wire <= 0.0) return arrival_tick;
    double start = (double)arrival_tick;
    if (m_tx_free_tick > start) {
      n_tx_stall_ticks += (unsigned long long)std::llround(m_tx_free_tick - start);
      start = m_tx_free_tick;
    }
    double finish = start + wire / m_raw_bytes_per_tick;
    m_tx_free_tick = finish;
    n_tx_user_bytes += payload_bytes;
    n_tx_wire_bytes += (unsigned long long)std::llround(wire);
    return (unsigned long long)std::ceil(finish);
  }

  double realized_rx_efficiency() const {
    if (n_rx_wire_bytes == 0) return m_spec.flit_efficiency;
    return (double)n_rx_user_bytes / (double)n_rx_wire_bytes;
  }

  unsigned long long n_tx_user_bytes;
  unsigned long long n_tx_wire_bytes;
  unsigned long long n_rx_user_bytes;
  unsigned long long n_rx_wire_bytes;
  unsigned long long n_tx_stall_ticks;
  unsigned long long n_rx_stall_ticks;

 private:
  hbf_ucie_spec_t m_spec;
  double m_raw_bytes_per_tick;
  double m_tx_credit;
  double m_rx_credit;
  double m_max_credit;
  double m_tx_free_tick;
  double m_rx_free_tick;
};

#endif  // HBF_LINK_H
