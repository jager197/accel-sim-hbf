// HBF v0.7.0: Event-Level Power & Coupled RC Thermal Model Aligned with OCP HBF v0.7.0 Table 34
//
// Energy accounting follows DRAMPower event-level accumulation (NAND sensing, program, erase,
// Base-Die LDPC decode, UCIe-A x64 wire energy, and temperature-dependent leakage).
// Thermal evolution integrates a HotSpot/3D-ICE-compatible lumped RC network (with optional
// external RC matrix parameter loading and GPU lateral thermal coupling).
//
// Thermal throttling states strictly match OCP HBF v0.7.0 Table 34 (pp. 106-107) & Fig. 36:
//   - NORMAL:            Full performance, CATTRIP=0, AXI Ready=1.
//   - LIGHT Throttling:  Enters at LTT, exits at RTT = LTT - hysteresis; sets MMIO 0x0018,
//                        reduces effective plane concurrency/rate (default 60%), AXI Ready=1.
//   - SEVERE Throttling: Enters at STT, asserts CATTRIP=1 and DEASSERTS Link Layer AXI Ready
//                        (halts admission of new Host IO commands while in-flight commands drain
//                        cleanly until cooled below STT - hysteresis).
//   - SHUTDOWN:          Enters at T_shutdown, CATTRIP=1, AXI Ready=0, flags thermal shutdown.
//
// Threshold defaults (LTT=70 C, STT=85 C, Shutdown=95 C, hysteresis=2 C) are configurable
// presets within OCP Offset 0x150 TTTEMP programmable range (60-124 C, 0.5 C resolution),
// NOT hardcoded OCP constants.

#ifndef HBF_THERMAL_H
#define HBF_THERMAL_H

#include <algorithm>
#include <cmath>

enum hbf_thermal_state_t {
  HBF_THERM_NORMAL   = 0,  // OCP Table 34: Normal (Full Performance, CATTRIP=0)
  HBF_THERM_LIGHT    = 1,  // OCP Table 34: Light Throttling (MMIO 0x0018, reduced rate, CATTRIP=0)
  HBF_THERM_SEVERE   = 2,  // OCP Table 34: Severe Throttling (CATTRIP=1, AXI Ready=0 -> halt new IO)
  HBF_THERM_SHUTDOWN = 3,  // OCP Table 34: Shutdown (CATTRIP=1, Link Error / Shutdown)
  // Legacy v0.6 enum aliases retained for source compatibility
  HBF_THERM_HEAVY    = HBF_THERM_SEVERE,
  HBF_THERM_CRITICAL = HBF_THERM_SHUTDOWN
};

struct hbf_thermal_config_t {
  bool enabled;
  double ambient_c;             // Ambient / heatsink cold-plate floor (default 40.0 C)
  double initial_temp_c;        // Starting junction temperature (default 45.0 C)
  double gpu_coupling_c;        // Lateral thermal coupling delta from adjacent GPU die (default 18.0 C)
  double r_th_c_per_w;          // Effective stack thermal resistance R_th (C/W, HotSpot/3D-ICE hook)
  double c_th_j_per_c;          // Effective stack thermal capacitance C_th (J/C, HotSpot/3D-ICE hook)
  double idle_power_w;          // Base-die + NAND standby leakage power at 45 C (default 4.5 W)
  // Event energy parameters (DRAMPower-style event energy table; nJ per operation)
  double e_read_page_nj;        // 4 KiB NAND sensing energy (default 32.0 nJ -> ~1.0 pJ/bit)
  double e_prog_page_nj;        // 4 KiB NAND program energy (default 240.0 nJ)
  double e_erase_block_nj;      // Block erase energy (default 1500.0 nJ)
  double e_ecc_page_nj;         // Base-die LDPC hard-decode energy (default 12.0 nJ)
  double e_ecc_soft_step_nj;    // Incremental soft-LDPC decode energy per soft step (default 18.0 nJ)
  double e_ucie_pj_per_bit;     // UCIe-A x64 wire energy (pJ/bit, default 0.50, UCIe 1.1 target)
  // OCP Offset 0x150 TTTEMP programmable thresholds (60-124 C, 0.5 C step; configurable presets)
  double t_light_c;             // LTT: Light Throttling entry (default 70.0 C)
  double t_heavy_c;             // STT: Severe Throttling entry -> CATTRIP=1, AXI Ready=0 (default 85.0 C)
  double t_critical_c;          // T_shutdown: Thermal Shutdown entry (default 95.0 C)
  double hysteresis_c;          // Hysteresis band LTT-RTT / STT-release (default 2.0 C)
  // Concurrency scaling for Light / fallback scaling for Severe in-flight drain
  double scale_light;           // Default 0.60
  double scale_heavy;           // In-flight concurrency cap during Severe drain (default 0.30)
  double scale_critical;        // Default 0.10
  bool severe_halts_axi_ready;  // OCP Table 34: true -> Severe/Shutdown deasserts AXI Ready to halt new IO
  unsigned update_interval_ticks;  // Thermal RC integration cadence (ticks, default 1000)
};

static inline hbf_thermal_config_t hbf_default_thermal_config() {
  hbf_thermal_config_t c = {};
  c.enabled = false;
  c.ambient_c = 40.0;
  c.initial_temp_c = 45.0;
  c.gpu_coupling_c = 18.0;
  c.r_th_c_per_w = 0.75;
  c.c_th_j_per_c = 0.35;
  c.idle_power_w = 4.5;
  c.e_read_page_nj = 32.0;
  c.e_prog_page_nj = 240.0;
  c.e_erase_block_nj = 1500.0;
  c.e_ecc_page_nj = 12.0;
  c.e_ecc_soft_step_nj = 18.0;
  c.e_ucie_pj_per_bit = 0.50;
  c.t_light_c = 70.0;
  c.t_heavy_c = 85.0;
  c.t_critical_c = 95.0;
  c.hysteresis_c = 2.0;
  c.scale_light = 0.60;
  c.scale_heavy = 0.30;
  c.scale_critical = 0.10;
  c.severe_halts_axi_ready = true;
  c.update_interval_ticks = 1000;
  return c;
}

class hbf_thermal_model_t {
 public:
  hbf_thermal_model_t()
      : m_temp_c(45.0),
        m_peak_temp_c(45.0),
        m_state(HBF_THERM_NORMAL),
        m_freq_mhz(1000.0),
        m_window_energy_nj(0.0),
        m_total_energy_nj(0.0),
        m_last_power_w(0.0),
        m_peak_power_w(0.0),
        m_ticks_since_update(0),
        m_total_ticks(0),
        m_mmio_0018_sticky(false),
        m_cattrip_sticky(false),
        m_shutdown_triggered(false) {
    m_cfg = hbf_default_thermal_config();
    for (int i = 0; i < 4; ++i) n_state_ticks[i] = 0;
    n_state_transitions = 0;
    n_axi_ready_stall_ticks = 0;
    n_cattrip_assertions = 0;
  }

  void configure(const hbf_thermal_config_t &cfg, double dram_freq_mhz) {
    m_cfg = cfg;
    m_freq_mhz = dram_freq_mhz > 0.0 ? dram_freq_mhz : 1000.0;
    m_temp_c = cfg.initial_temp_c;
    m_peak_temp_c = cfg.initial_temp_c;
    m_state = HBF_THERM_NORMAL;
    m_window_energy_nj = 0.0;
    m_total_energy_nj = 0.0;
    m_last_power_w = cfg.idle_power_w;
    m_peak_power_w = cfg.idle_power_w;
    m_ticks_since_update = 0;
    m_total_ticks = 0;
    m_mmio_0018_sticky = false;
    m_cattrip_sticky = false;
    m_shutdown_triggered = false;
    for (int i = 0; i < 4; ++i) n_state_ticks[i] = 0;
    n_state_transitions = 0;
    n_axi_ready_stall_ticks = 0;
    n_cattrip_assertions = 0;
    update_throttle_state();
  }

  // External 3D-ICE / HotSpot thermal network parameter injection hook.
  void load_external_rc_params(double r_th_c_per_w, double c_th_j_per_c,
                               double gpu_coupling_c) {
    if (r_th_c_per_w > 0.0) m_cfg.r_th_c_per_w = r_th_c_per_w;
    if (c_th_j_per_c > 0.0) m_cfg.c_th_j_per_c = c_th_j_per_c;
    m_cfg.gpu_coupling_c = gpu_coupling_c;
  }

  bool enabled() const { return m_cfg.enabled; }
  double temperature_c() const { return m_temp_c; }
  double peak_temperature_c() const { return m_peak_temp_c; }
  double current_power_w() const { return m_last_power_w; }
  double peak_power_w() const { return m_peak_power_w; }
  double total_energy_j() const { return m_total_energy_nj * 1e-9; }
  hbf_thermal_state_t state() const { return m_state; }

  // OCP Table 34 signals & sticky MMIO status
  bool cattrip_asserted() const {
    return m_cfg.enabled &&
           (m_state == HBF_THERM_SEVERE || m_state == HBF_THERM_SHUTDOWN);
  }
  bool axi_ready_deasserted() const {
    return m_cfg.enabled && m_cfg.severe_halts_axi_ready &&
           (m_state == HBF_THERM_SEVERE || m_state == HBF_THERM_SHUTDOWN);
  }
  bool mmio_0018_sticky() const { return m_mmio_0018_sticky; }
  bool cattrip_sticky() const { return m_cattrip_sticky; }
  bool shutdown_triggered() const { return m_shutdown_triggered; }

  const char *state_name() const {
    switch (m_state) {
      case HBF_THERM_NORMAL:   return "NORMAL";
      case HBF_THERM_LIGHT:    return "LIGHT";
      case HBF_THERM_SEVERE:   return "SEVERE";
      case HBF_THERM_SHUTDOWN: return "SHUTDOWN";
    }
    return "NORMAL";
  }

  // Dynamic concurrency/rate multiplier dictated by OCP Table 34 state.
  double throttle_scale() const {
    if (!m_cfg.enabled) return 1.0;
    switch (m_state) {
      case HBF_THERM_NORMAL:   return 1.0;
      case HBF_THERM_LIGHT:    return m_cfg.scale_light;
      case HBF_THERM_SEVERE:   return m_cfg.scale_heavy;
      case HBF_THERM_SHUTDOWN: return m_cfg.scale_critical;
    }
    return 1.0;
  }

  unsigned effective_max_active(unsigned base_max_active) const {
    if (!m_cfg.enabled || base_max_active <= 1) return base_max_active;
    unsigned scaled = (unsigned)std::floor((double)base_max_active * throttle_scale());
    return scaled > 0 ? scaled : 1;
  }

  // Event energy recording hooks (O(1) float add)
  void record_read_page(unsigned extra_senses = 0, unsigned soft_steps = 0) {
    if (!m_cfg.enabled) return;
    double e = m_cfg.e_read_page_nj * (1.0 + (double)extra_senses) +
               m_cfg.e_ecc_page_nj +
               m_cfg.e_ecc_soft_step_nj * (double)soft_steps;
    m_window_energy_nj += e;
    m_total_energy_nj += e;
  }
  void record_program_page() {
    if (!m_cfg.enabled) return;
    m_window_energy_nj += m_cfg.e_prog_page_nj;
    m_total_energy_nj += m_cfg.e_prog_page_nj;
  }
  void record_erase_block() {
    if (!m_cfg.enabled) return;
    m_window_energy_nj += m_cfg.e_erase_block_nj;
    m_total_energy_nj += m_cfg.e_erase_block_nj;
  }
  void record_ucie_wire_bytes(unsigned wire_bytes) {
    if (!m_cfg.enabled || wire_bytes == 0) return;
    double e = (double)wire_bytes * 8.0 * m_cfg.e_ucie_pj_per_bit * 1e-3;
    m_window_energy_nj += e;
    m_total_energy_nj += e;
  }

  // Event-driven fast-forward advancement over arbitrary elapsed time dt_ns (used by libhbf).
  void advance_ns(double dt_ns) {
    if (!m_cfg.enabled || dt_ns <= 0.0) return;
    double dt_s = dt_ns * 1e-9;
    unsigned long long eq_ticks = (unsigned long long)std::llround(dt_s * m_freq_mhz * 1e6);
    if (eq_ticks == 0) eq_ticks = 1;
    m_total_ticks += eq_ticks;
    n_state_ticks[(int)m_state] += eq_ticks;
    if (axi_ready_deasserted()) n_axi_ready_stall_ticks += eq_ticks;
    step_rc_seconds(dt_s);
  }

  // Tick-driven advancement (used by Accel-Sim / GPGPU-Sim controller).
  void advance(unsigned ticks = 1) {
    if (!m_cfg.enabled) return;
    m_ticks_since_update += ticks;
    m_total_ticks += ticks;
    n_state_ticks[(int)m_state] += ticks;
    if (axi_ready_deasserted()) n_axi_ready_stall_ticks += ticks;
    unsigned cadence =
        m_cfg.update_interval_ticks > 0 ? m_cfg.update_interval_ticks : 1000;
    if (m_ticks_since_update >= cadence) {
      double dt_s = (double)m_ticks_since_update / (m_freq_mhz * 1e6);
      step_rc_seconds(dt_s);
      m_ticks_since_update = 0;
    }
  }

  void flush_window() {
    if (!m_cfg.enabled || m_ticks_since_update == 0) return;
    double dt_s = (double)m_ticks_since_update / (m_freq_mhz * 1e6);
    step_rc_seconds(dt_s);
    m_ticks_since_update = 0;
  }

  double avg_power_w() const {
    if (m_total_ticks == 0) return m_cfg.idle_power_w;
    double tot_s = (double)m_total_ticks / (m_freq_mhz * 1e6);
    if (tot_s <= 0.0) return m_cfg.idle_power_w;
    return (m_total_energy_nj * 1e-9) / tot_s + m_cfg.idle_power_w;
  }

  unsigned long long n_state_ticks[4];
  unsigned long long n_state_transitions;
  unsigned long long n_axi_ready_stall_ticks;
  unsigned long long n_cattrip_assertions;

 private:
  void step_rc_seconds(double dt_s) {
    if (dt_s <= 0.0) return;
    double dyn_w = (m_window_energy_nj * 1e-9) / dt_s;
    m_window_energy_nj = 0.0;
    double leak_scale = 1.0 + 0.01 * std::max(0.0, m_temp_c - 45.0);
    double p_tot = dyn_w + m_cfg.idle_power_w * leak_scale;
    m_last_power_w = p_tot;
    if (p_tot > m_peak_power_w) m_peak_power_w = p_tot;

    double t_eq = m_cfg.ambient_c + m_cfg.gpu_coupling_c + p_tot * m_cfg.r_th_c_per_w;
    double tau = m_cfg.r_th_c_per_w * m_cfg.c_th_j_per_c;
    if (tau > 1e-12) {
      double alpha = 1.0 - std::exp(-dt_s / tau);
      m_temp_c += (t_eq - m_temp_c) * alpha;
    } else {
      m_temp_c = t_eq;
    }
    if (m_temp_c > m_peak_temp_c) m_peak_temp_c = m_temp_c;
    update_throttle_state();
  }

  void update_throttle_state() {
    hbf_thermal_state_t prev = m_state;
    double h = m_cfg.hysteresis_c;
    if (m_temp_c >= m_cfg.t_critical_c) {
      m_state = HBF_THERM_SHUTDOWN;
    } else if (m_state == HBF_THERM_SHUTDOWN && m_temp_c >= m_cfg.t_critical_c - h) {
      m_state = HBF_THERM_SHUTDOWN;
    } else if (m_temp_c >= m_cfg.t_heavy_c) {
      m_state = HBF_THERM_SEVERE;
    } else if (m_state >= HBF_THERM_SEVERE && m_temp_c >= m_cfg.t_heavy_c - h) {
      m_state = HBF_THERM_SEVERE;
    } else if (m_temp_c >= m_cfg.t_light_c) {
      m_state = HBF_THERM_LIGHT;
    } else if (m_state >= HBF_THERM_LIGHT && m_temp_c >= m_cfg.t_light_c - h) {
      m_state = HBF_THERM_LIGHT;
    } else {
      m_state = HBF_THERM_NORMAL;
    }
    if (m_state >= HBF_THERM_LIGHT) m_mmio_0018_sticky = true;
    if (m_state >= HBF_THERM_SEVERE) m_cattrip_sticky = true;
    if (m_state == HBF_THERM_SHUTDOWN) m_shutdown_triggered = true;
    if (m_state != prev) {
      n_state_transitions++;
      if (prev < HBF_THERM_SEVERE && m_state >= HBF_THERM_SEVERE) {
        n_cattrip_assertions++;
      }
    }
  }

  hbf_thermal_config_t m_cfg;
  double m_temp_c;
  double m_peak_temp_c;
  hbf_thermal_state_t m_state;
  double m_freq_mhz;
  double m_window_energy_nj;
  double m_total_energy_nj;
  double m_last_power_w;
  double m_peak_power_w;
  unsigned m_ticks_since_update;
  unsigned long long m_total_ticks;
  bool m_mmio_0018_sticky;
  bool m_cattrip_sticky;
  bool m_shutdown_triggered;
};

#endif  // HBF_THERMAL_H
