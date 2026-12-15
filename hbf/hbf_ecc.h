// HBF v0.7.0: Literature-Grounded 3D TLC NAND RBER & Progressive Multi-Level LDPC Model
//
// Strictly separates two physical layers (avoiding conflating LDPC capability with temperature):
//
// Layer 1 — NAND Flash Media Cell Physics (Raw Bit Error Rate, RBER):
//   Grounded in Cai et al. (Proc. IEEE 2017) and Luo et al. (HPCA 2018 "HeatWatch" /
//   SIGMETRICS 2018) 3D TLC NAND characterization:
//     RBER(P, t_ret, N_rd, T_op, T_prog) =
//       eps_0                                                          (base program error)
//       + alpha_p * (P / 1000)^k_p                                     (power-law P/E wear)
//       + alpha_r * (P / 1000)^k_r * (t_ret * AF(T_op))^m_r            (Arrhenius retention)
//       + alpha_d * (P / 1000)^k_d * (N_rd / 1e6)^m_d                  (read disturb)
//       + alpha_ct * (T_op - T_prog)^2                                 (cross-temp Vth shift)
//   where AF(T) = exp((Ea / kB) * (1/T_ref_K - 1/T_op_K)), Ea = 1.1 eV (JEDEC JESD218 / Luo'18).
//   Realized bit errors per 1 KiB LDPC codeword (4 codewords per 4 KiB page) are sampled
//   from Poisson(N_cw_bits * RBER) so tail errors emerge stochastically.
//
// Layer 2 — Temperature-Independent Progressive Multi-Level LDPC Decoder:
//   Grounded in Zhao et al. (USENIX FAST 2013 "LDPC-in-SSD"):
//   LDPC error-correction strength depends solely on code rate (e.g., 4 KiB + 512 B OOB,
//   R = 0.889) and sensing precision — NOT on temperature. When the worst codeword's realized
//   bit-error fraction exceeds hard-decision capability (Level 0, 1-read), the controller
//   escalates progressively through 2-, 3-, 5-, and 7-level soft-decision LLR sensing:
//     Level 0 (Hard 1-read):  cap <= 1.5e-3, +0 extra sense,  t_hard decode
//     Level 1 (2-level soft): cap <= 2.6e-3, +1 extra sense,  t_hard + 1*t_soft
//     Level 2 (3-level soft): cap <= 4.0e-3, +2 extra senses, t_hard + 2*t_soft
//     Level 3 (5-level soft): cap <= 6.0e-3, +4 extra senses, t_hard + 4*t_soft
//     Level 4 (7-level soft): cap <= 8.5e-3, +6 extra senses, t_hard + 6*t_soft
//     > Level 4: UECC (uncorrectable codeword failure).

#ifndef HBF_ECC_H
#define HBF_ECC_H

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>

static constexpr unsigned HBF_LDPC_NUM_LEVELS = 5;  // L0(Hard), L1(2-lvl), L2(3-lvl), L3(5-lvl), L4(7-lvl)

struct hbf_ecc_config_t {
  bool enabled;
  // Codeword & OOB parameters (Zhao et al. FAST '13: 1 KiB codewords, 512 B OOB / 4 KiB page)
  unsigned oob_bytes_per_page;       // LDPC parity bytes per 4 KiB page (default 512 B, R=0.889)
  unsigned codeword_bytes;           // Individual LDPC codeword payload size (default 1024 B)
  unsigned hard_decode_ticks;        // Level-0 hard-decision LDPC decode latency (default 100 ticks)
  unsigned soft_decode_ticks;        // Incremental soft-LDPC iterative decode latency per level step (default 350 ticks)
  unsigned max_retries;              // Max soft-sensing escalation level index (1..4, default 4 -> up to 7-level soft)

  // Layer-1 NAND media physics parameters (Cai et al. Proc. IEEE '17; Luo et al. HPCA '18)
  double base_rber;                  // Fresh-page baseline RBER eps_0 (default 1.0e-4)
  double pec_rber_coeff;             // alpha_p: wear RBER at 1K PEC (default 1.8e-4)
  double pec_exponent;               // k_p: power-law PEC wear exponent (default 1.35)
  double ret_rber_coeff;             // alpha_r: retention RBER coeff (default 2.5e-5)
  double ret_pec_exponent;           // k_r: retention wear coupling exponent (default 0.85)
  double ret_time_exponent;          // m_r: retention time power exponent (default 0.45)
  double retention_hours;            // Effective retention age in hours (default 24.0 h)
  double activation_energy_ev;       // Arrhenius Ea for 3D TLC charge trap (default 1.1 eV, JEDEC JESD218)
  double temp_ref_c;                 // Reference temperature for AF=1 (default 30.0 C)
  double prog_temp_c;                // Temperature at program time for cross-temp Vth shift (default 45.0 C)
  double cross_temp_coeff;           // alpha_ct: cross-temp Vth shift coeff K^-2 (default 1.2e-7)
  double read_disturb_rber_coeff;    // alpha_d: read-disturb RBER at 1e6 reads (default 3.0e-4)
  double rd_pec_exponent;            // k_d: read-disturb wear coupling exponent (default 0.50)
  double rd_count_exponent;          // m_d: read-disturb count power exponent (default 0.80)

  // Layer-2 Temperature-independent LDPC progressive correction capabilities (Zhao et al. FAST '13)
  double level_rber_cap[HBF_LDPC_NUM_LEVELS];       // Max correctable codeword RBER per level
  unsigned level_extra_senses[HBF_LDPC_NUM_LEVELS]; // Extra sensing passes per level: {0, 1, 2, 4, 6}
  unsigned level_soft_steps[HBF_LDPC_NUM_LEVELS];   // Soft-decode latency multiplier per level: {0, 1, 2, 4, 6}

  // Legacy convenience aliases retained for v0.6 compatibility
  double temp_doubling_c;
  double hard_correct_rber;
  double soft_step_rber;

  unsigned long long reclaim_reads;  // Block read-disturb threshold triggering Read Reclaim
  unsigned initial_pec;              // Starting PEC age for aging-sensitivity sweeps
};

static inline hbf_ecc_config_t hbf_default_ecc_config() {
  hbf_ecc_config_t c = {};
  c.enabled = false;
  c.oob_bytes_per_page = 512;
  c.codeword_bytes = 1024;
  c.hard_decode_ticks = 100;
  c.soft_decode_ticks = 350;
  c.max_retries = 4;

  // 3D TLC NAND RBER physics defaults (Cai Proc. IEEE '17; Luo HPCA '18)
  c.base_rber = 1.0e-4;
  c.pec_rber_coeff = 1.8e-4;
  c.pec_exponent = 1.35;
  c.ret_rber_coeff = 2.5e-5;
  c.ret_pec_exponent = 0.85;
  c.ret_time_exponent = 0.45;
  c.retention_hours = 24.0;
  c.activation_energy_ev = 1.1;
  c.temp_ref_c = 30.0;
  c.prog_temp_c = 45.0;
  c.cross_temp_coeff = 1.2e-7;
  c.read_disturb_rber_coeff = 3.0e-4;
  c.rd_pec_exponent = 0.50;
  c.rd_count_exponent = 0.80;

  // Progressive LDPC capabilities (Zhao et al. FAST '13: 1/2/3/5/7-level sensing)
  c.level_rber_cap[0] = 1.5e-3;  // Hard decision (1-read)
  c.level_rber_cap[1] = 2.6e-3;  // 2-level soft sensing (+1 shift)
  c.level_rber_cap[2] = 4.0e-3;  // 3-level soft sensing (+2 shifts)
  c.level_rber_cap[3] = 6.0e-3;  // 5-level soft sensing (+4 shifts)
  c.level_rber_cap[4] = 8.5e-3;  // 7-level soft sensing (+6 shifts)

  c.level_extra_senses[0] = 0;
  c.level_extra_senses[1] = 1;
  c.level_extra_senses[2] = 2;
  c.level_extra_senses[3] = 4;
  c.level_extra_senses[4] = 6;

  c.level_soft_steps[0] = 0;
  c.level_soft_steps[1] = 1;
  c.level_soft_steps[2] = 2;
  c.level_soft_steps[3] = 4;
  c.level_soft_steps[4] = 6;

  c.temp_doubling_c = 25.0;
  c.hard_correct_rber = c.level_rber_cap[0];
  c.soft_step_rber = 1.5e-3;
  c.reclaim_reads = 1000000ull;
  c.initial_pec = 0;
  return c;
}

struct hbf_ecc_outcome_t {
  unsigned ldpc_level;           // 0=Hard, 1=2-lvl, 2=3-lvl, 3=5-lvl, 4=7-lvl, 5=UECC
  unsigned extra_sense_retries;  // Additional NAND shift-sensing passes required
  unsigned decode_ticks;         // Total LDPC decode ticks (hard + progressive soft)
  unsigned tsv_total_bytes;      // User page bytes + OOB parity bytes
  double rber;                   // Mean physical media RBER at read time
  double realized_cw_rber;       // Worst-codeword sampled bit-error ratio in this page
  unsigned max_cw_bit_errors;    // Worst-codeword sampled bit errors
  bool soft_ldpc_used;
  bool reclaim_triggered;
  bool uncorrectable;
};

class hbf_ecc_model_t {
 public:
  hbf_ecc_model_t()
      : n_reads_checked(0),
        n_hard_pass(0),
        n_retry_events(0),
        n_total_retry_passes(0),
        n_soft_ldpc_invocations(0),
        n_reclaim_triggers(0),
        n_uncorrectable(0),
        m_sum_rber(0.0),
        m_max_rber(0.0),
        m_rng_state(0x9e3779b97f4a7c15ull) {
    m_cfg = hbf_default_ecc_config();
    for (unsigned i = 0; i < HBF_LDPC_NUM_LEVELS; ++i) n_level_counts[i] = 0;
  }

  void configure(const hbf_ecc_config_t &cfg) {
    m_cfg = cfg;
    if (m_cfg.hard_correct_rber > 0.0 &&
        std::fabs(m_cfg.hard_correct_rber - m_cfg.level_rber_cap[0]) > 1e-12) {
      m_cfg.level_rber_cap[0] = m_cfg.hard_correct_rber;
    }
  }
  bool enabled() const { return m_cfg.enabled; }
  const hbf_ecc_config_t &config() const { return m_cfg; }
  void reset_rng(uint64_t seed = 0x9e3779b97f4a7c15ull) { m_rng_state = seed; }

  // Record a block erase: clears read-disturb counter and increments PEC.
  void on_block_erase(unsigned long long block_key) {
    m_block_reads[block_key] = 0;
    m_block_pec[block_key] = get_block_pec(block_key) + 1;
  }

  unsigned get_block_pec(unsigned long long block_key) const {
    auto it = m_block_pec.find(block_key);
    return it == m_block_pec.end() ? m_cfg.initial_pec : it->second;
  }

  unsigned long long get_block_reads(unsigned long long block_key) const {
    auto it = m_block_reads.find(block_key);
    return it == m_block_reads.end() ? 0 : it->second;
  }

  // Arrhenius thermal acceleration factor AF(T) relative to temp_ref_c (JEDEC JESD218).
  double arrhenius_factor(double temp_c) const {
    static constexpr double kBoltzmannEvPerK = 8.617333262e-5;
    double t_ref_k = std::max(250.0, m_cfg.temp_ref_c + 273.15);
    double t_op_k = std::max(250.0, temp_c + 273.15);
    double expo = (m_cfg.activation_energy_ev / kBoltzmannEvPerK) *
                  (1.0 / t_ref_k - 1.0 / t_op_k);
    if (expo > 16.0) expo = 16.0;
    if (expo < -16.0) expo = -16.0;
    return std::exp(expo);
  }

  // Layer-1 NAND media RBER physics model (Cai et al. Proc. IEEE '17; Luo et al. HPCA '18).
  double compute_rber(unsigned pec, unsigned long long block_reads,
                      double temp_c) const {
    double p_norm = (double)pec / 1000.0;
    double p_eff = std::max(0.05, p_norm);

    // 1. Power-law P/E wear error
    double r_wear = (pec > 0) ? (m_cfg.pec_rber_coeff * std::pow(p_norm, m_cfg.pec_exponent)) : 0.0;

    // 2. Arrhenius thermally accelerated retention error
    double af = arrhenius_factor(temp_c);
    double t_eff_h = std::max(0.0, m_cfg.retention_hours) * af;
    double r_ret = (t_eff_h > 0.0)
        ? (m_cfg.ret_rber_coeff * std::pow(p_eff, m_cfg.ret_pec_exponent) *
           std::pow(t_eff_h, m_cfg.ret_time_exponent))
        : 0.0;

    // 3. Read-disturb error (coupled weakly to PEC wear)
    double rd_norm = (double)block_reads / 1.0e6;
    double r_rd = (block_reads > 0)
        ? (m_cfg.read_disturb_rber_coeff * std::pow(p_eff, m_cfg.rd_pec_exponent) *
           std::pow(rd_norm, m_cfg.rd_count_exponent))
        : 0.0;

    // 4. Cross-temperature Vth sensing shift error (Luo et al. HPCA '18)
    double dt = temp_c - m_cfg.prog_temp_c;
    double r_ct = m_cfg.cross_temp_coeff * dt * dt;

    double total = m_cfg.base_rber + r_wear + r_ret + r_rd + r_ct;
    if (total > 0.05) total = 0.05;
    return total;
  }

  // Evaluate a 4 KiB page read through Layer-1 (media RBER + codeword error sampling)
  // and Layer-2 (temperature-independent progressive LDPC sensing/decoding).
  hbf_ecc_outcome_t evaluate_read(unsigned long long block_key,
                                  unsigned page_bytes, double temp_c) {
    hbf_ecc_outcome_t out = {};
    out.tsv_total_bytes = page_bytes;
    if (!m_cfg.enabled) return out;

    unsigned long long &rd = m_block_reads[block_key];
    rd++;
    unsigned pec = get_block_pec(block_key);

    if (m_cfg.reclaim_reads > 0 && rd >= m_cfg.reclaim_reads) {
      out.reclaim_triggered = true;
      n_reclaim_triggers++;
      rd = 0;
    }

    // Layer 1: NAND media RBER -> sample bit errors across each 1 KiB codeword
    double mean_rber = compute_rber(pec, rd, temp_c);
    out.rber = mean_rber;
    out.tsv_total_bytes = page_bytes + m_cfg.oob_bytes_per_page;

    unsigned cw_bytes = m_cfg.codeword_bytes > 0 ? m_cfg.codeword_bytes : 1024;
    unsigned num_cw = (page_bytes + cw_bytes - 1) / cw_bytes;
    if (num_cw == 0) num_cw = 1;
    unsigned cw_bits = cw_bytes * 8;
    double lambda = mean_rber * (double)cw_bits;

    unsigned max_errs = 0;
    for (unsigned c = 0; c < num_cw; ++c) {
      unsigned errs = sample_poisson(lambda);
      if (errs > max_errs) max_errs = errs;
    }
    out.max_cw_bit_errors = max_errs;
    out.realized_cw_rber = (double)max_errs / (double)cw_bits;

    n_reads_checked++;
    m_sum_rber += mean_rber;
    if (mean_rber > m_max_rber) m_max_rber = mean_rber;

    // Layer 2: Temperature-independent progressive multi-level LDPC decoder (Zhao FAST '13)
    unsigned max_lvl = std::min(m_cfg.max_retries, HBF_LDPC_NUM_LEVELS - 1);
    bool decoded = false;
    for (unsigned lvl = 0; lvl <= max_lvl; ++lvl) {
      if (out.realized_cw_rber <= m_cfg.level_rber_cap[lvl]) {
        out.ldpc_level = lvl;
        out.extra_sense_retries = m_cfg.level_extra_senses[lvl];
        out.decode_ticks =
            m_cfg.hard_decode_ticks + m_cfg.level_soft_steps[lvl] * m_cfg.soft_decode_ticks;
        out.soft_ldpc_used = (lvl > 0);
        n_level_counts[lvl]++;
        if (lvl == 0) {
          n_hard_pass++;
        } else {
          n_retry_events++;
          n_total_retry_passes += out.extra_sense_retries;
          n_soft_ldpc_invocations++;
        }
        decoded = true;
        break;
      }
    }

    if (!decoded) {
      out.ldpc_level = HBF_LDPC_NUM_LEVELS;
      out.extra_sense_retries = m_cfg.level_extra_senses[max_lvl];
      out.decode_ticks =
          m_cfg.hard_decode_ticks + m_cfg.level_soft_steps[max_lvl] * m_cfg.soft_decode_ticks;
      out.soft_ldpc_used = true;
      out.uncorrectable = true;
      n_retry_events++;
      n_total_retry_passes += out.extra_sense_retries;
      n_soft_ldpc_invocations++;
      n_uncorrectable++;
    }
    return out;
  }

  double avg_rber() const {
    return n_reads_checked > 0 ? m_sum_rber / (double)n_reads_checked : 0.0;
  }
  double max_rber() const { return m_max_rber; }
  double retry_rate() const {
    return n_reads_checked > 0 ? (double)n_retry_events / (double)n_reads_checked : 0.0;
  }

  unsigned long long n_reads_checked;
  unsigned long long n_hard_pass;
  unsigned long long n_retry_events;
  unsigned long long n_total_retry_passes;
  unsigned long long n_soft_ldpc_invocations;
  unsigned long long n_reclaim_triggers;
  unsigned long long n_uncorrectable;
  unsigned long long n_level_counts[HBF_LDPC_NUM_LEVELS];

 private:
  double next_uniform01() {
    uint64_t z = (m_rng_state += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    z = z ^ (z >> 31);
    return (double)((z >> 11) + 1ull) * (1.0 / 9007199254740993.0);
  }

  unsigned sample_poisson(double lambda) {
    if (lambda <= 0.0) return 0;
    if (lambda < 30.0) {
      double L = std::exp(-lambda);
      unsigned k = 0;
      double p = 1.0;
      do {
        ++k;
        p *= next_uniform01();
      } while (p > L && k < 512);
      return k - 1;
    }
    double u1 = std::max(1e-12, next_uniform01());
    double u2 = next_uniform01();
    double z = std::sqrt(-2.0 * std::log(u1)) * std::cos(6.283185307179586 * u2);
    double val = std::round(lambda + std::sqrt(lambda) * z);
    return val > 0.0 ? (unsigned)val : 0u;
  }

  hbf_ecc_config_t m_cfg;
  std::map<unsigned long long, unsigned long long> m_block_reads;
  std::map<unsigned long long, unsigned> m_block_pec;
  double m_sum_rber;
  double m_max_rber;
  uint64_t m_rng_state;
};

#endif  // HBF_ECC_H
