// HBF v0.6.0: Event-Level Energy, Package RC Thermal Network & OCP Table 34 Throttling
//
// Models coupled thermal & power behavior of an HBF stack co-packaged beside
// a GPU/HBM accelerator:
//   1. Event-level dynamic energy accounting (pJ / nJ):
//        - NAND page sense, page program, block erase
//        - Base-die ECC decode + Core TSV transfer
//        - UCIe-A mainband TX/RX wire energy (pJ/bit)
//        - Static leakage / idle power (temperature-dependent)
//   2. Lumped 2-node package RC thermal network (Base Die + Stacked NAND Dies)
//      with lateral thermal coupling from neighboring GPU/HBM heat dissipation.
//   3. OCP HBF v0.7.0 Table 34 4-State Thermal Throttling with hysteresis:
//        - NORMAL   (T < T_light):  100% issue concurrency / rate
//        - LIGHT    (T >= T_light):  75% max_active / bandwidth throttle
//        - HEAVY    (T >= T_heavy):  40% max_active / bandwidth throttle
//        - CRITICAL (T >= T_crit):   15% emergency throttle to protect retention

#ifndef HBF_THERMAL_H
#define HBF_THERMAL_H

#include <algorithm>
#include <cmath>

enum hbf_thermal_state_t {
  HBF_THERM_NORMAL = 0,
  HBF_THERM_LIGHT = 1,
  HBF_THERM_HEAVY = 2,
  HBF_THERM_CRITICAL = 3
};

struct hbf_thermal_config_t {
  bool enabled;
  double ambient_c;             // Ambient / heatsink cold-plate temp (default 40.0 C)
  double initial_temp_c;        // Starting HBF stack temp (default 45.0 C)
  double gpu_coupling_c;        // Steady lateral temp rise from co-packaged GPU/HBM (default 18.0 C)
  double r_th_c_per_w;          // Stack-to-heatsink thermal resistance (C/W, default 0.75)
  double c_th_j_per_c;          // Effective stack thermal capacitance (J/C, default 0.35; smaller for fast micro-sweeps)
  double idle_power_w;          // Base die + standby leakage power (W, default 4.5 W)
  // Per-event dynamic energy parameters (nJ)
  double e_read_page_nj;        // 4 KiB NAND sense energy (default 32.0 nJ -> ~1.0 pJ/bit)
  double e_prog_page_nj;        // 4 KiB NAND program energy (default 240.0 nJ)
  double e_erase_block_nj;      // Block erase energy (default 1500.0 nJ)
  double e_ecc_page_nj;         // Base-die LDPC decode energy (default 12.0 nJ)
  double e_ucie_pj_per_bit;     // UCIe-A x64 wire energy (pJ/bit, default 0.50)
  // OCP Table 34 thermal throttling thresholds (C) and hysteresis (C)
  double t_light_c;             // Default 70.0 C
  double t_heavy_c;             // Default 80.0 C
  double t_critical_c;          // Default 88.0 C
  double hysteresis_c;          // Default 2.0 C
  // Effective concurrency / rate scales per thermal state
  double scale_light;           // Default 0.75
  double scale_heavy;           // Default 0.40
  double scale_critical;        // Default 0.15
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
  c.e_ucie_pj_per_bit = 0.50;
  c.t_light_c = 70.0;
  c.t_heavy_c = 80.0;
  c.t_critical_c = 88.0;
  c.hysteresis_c = 2.0;
  c.scale_light = 0.75;
  c.scale_heavy = 0.40;
  c.scale_critical = 0.15;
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
        m_total_ticks(0) {
    m_cfg = hbf_default_thermal_config();
    for (int i = 0; i < 4; ++i) n_state_ticks[i] = 0;
    n_state_transitions = 0;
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
    for (int i = 0; i < 4; ++i) n_state_ticks[i] = 0;
    n_state_transitions = 0;
    update_throttle_state();
  }

  bool enabled() const { return m_cfg.enabled; }
  double temperature_c() const { return m_temp_c; }
  double peak_temperature_c() const { return m_peak_temp_c; }
  double current_power_w() const { return m_last_power_w; }
  double peak_power_w() const { return m_peak_power_w; }
  double total_energy_j() const { return m_total_energy_nj * 1e-9; }
  hbf_thermal_state_t state() const { return m_state; }

  const char *state_name() const {
    switch (m_state) {
      case HBF_THERM_NORMAL: return "NORMAL";
      case HBF_THERM_LIGHT: return "LIGHT";
      case HBF_THERM_HEAVY: return "HEAVY";
      case HBF_THERM_CRITICAL: return "CRITICAL";
    }
    return "NORMAL";
  }

  // Dynamic concurrency/rate multiplier dictated by OCP Table 34 state.
  double throttle_scale() const {
    if (!m_cfg.enabled) return 1.0;
    switch (m_state) {
      case HBF_THERM_NORMAL: return 1.0;
      case HBF_THERM_LIGHT: return m_cfg.scale_light;
      case HBF_THERM_HEAVY: return m_cfg.scale_heavy;
      case HBF_THERM_CRITICAL: return m_cfg.scale_critical;
    }
    return 1.0;
  }

  unsigned effective_max_active(unsigned base_max_active) const {
    if (!m_cfg.enabled || base_max_active <= 1) return base_max_active;
    unsigned scaled = (unsigned)std::floor((double)base_max_active * throttle_scale());
    return scaled > 0 ? scaled : 1;
  }

  // Event energy recording hooks (always low-cost O(1) float add)
  void record_read_page(unsigned retries = 0) {
    if (!m_cfg.enabled) return;
    double e = m_cfg.e_read_page_nj * (1.0 + (double)retries) + m_cfg.e_ecc_page_nj;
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
    // 8 bits/byte * pJ/bit * 1e-3 nJ/pJ
    double e = (double)wire_bytes * 8.0 * m_cfg.e_ucie_pj_per_bit * 1e-3;
    m_window_energy_nj += e;
    m_total_energy_nj += e;
  }

  // Advance thermal clock by `ticks` DRAM cycles; integrates the lumped RC
  // ODE: C_th * dT/dt = P_total - (T - (T_amb + T_gpu_coupling)) / R_th.
  void advance(unsigned ticks = 1) {
    if (!m_cfg.enabled) return;
    m_ticks_since_update += ticks;
    m_total_ticks += ticks;
    n_state_ticks[(int)m_state] += ticks;
    unsigned cadence =
        m_cfg.update_interval_ticks > 0 ? m_cfg.update_interval_ticks : 1000;
    if (m_ticks_since_update >= cadence) {
      step_rc(m_ticks_since_update);
      m_ticks_since_update = 0;
    }
  }

  void flush_window() {
    if (!m_cfg.enabled || m_ticks_since_update == 0) return;
    step_rc(m_ticks_since_update);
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

 private:
  void step_rc(unsigned ticks) {
    double dt_s = (double)ticks / (m_freq_mhz * 1e6);
    if (dt_s <= 0.0) return;
    double dyn_w = (m_window_energy_nj * 1e-9) / dt_s;
    m_window_energy_nj = 0.0;
    // Mild temperature-dependent leakage scaling (+1% per C above 45C)
    double leak_scale = 1.0 + 0.01 * std::max(0.0, m_temp_c - 45.0);
    double p_tot = dyn_w + m_cfg.idle_power_w * leak_scale;
    m_last_power_w = p_tot;
    if (p_tot > m_peak_power_w) m_peak_power_w = p_tot;

    // Exact exponential step for linear 1st-order RC ODE (unconditionally stable)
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
      m_state = HBF_THERM_CRITICAL;
    } else if (m_state == HBF_THERM_CRITICAL && m_temp_c >= m_cfg.t_critical_c - h) {
      m_state = HBF_THERM_CRITICAL;
    } else if (m_temp_c >= m_cfg.t_heavy_c) {
      m_state = HBF_THERM_HEAVY;
    } else if (m_state >= HBF_THERM_HEAVY && m_temp_c >= m_cfg.t_heavy_c - h) {
      m_state = HBF_THERM_HEAVY;
    } else if (m_temp_c >= m_cfg.t_light_c) {
      m_state = HBF_THERM_LIGHT;
    } else if (m_state >= HBF_THERM_LIGHT && m_temp_c >= m_cfg.t_light_c - h) {
      m_state = HBF_THERM_LIGHT;
    } else {
      m_state = HBF_THERM_NORMAL;
    }
    if (m_state != prev) n_state_transitions++;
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
};

#endif  // HBF_THERMAL_H
