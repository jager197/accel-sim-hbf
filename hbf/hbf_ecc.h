// HBF v0.6.0: LDPC ECC, RBER, Read Retry Tail Latency & Read Disturb Model
//
// Models 3D NAND reliability effects on the HBF read path:
//   1. LDPC OOB codeword overhead (user 4 KiB + parity bytes over Core TSV)
//      and hard-decision / soft-decision decode latency stages.
//   2. Physical Raw Bit Error Rate (RBER) driven by:
//        - Program/Erase wear (PEC)
//        - Package temperature T (Arrhenius acceleration)
//        - Retention time
//        - Per-block Read Disturb count (cumulative senses since erase/refresh)
//   3. Multi-level Read Retry escalation when RBER approaches/exceeds the LDPC
//      hard-decision correction capability, injecting realistic retry sensing
//      + soft-LDPC tail latency and flagging Read Reclaim / Refresh events.

#ifndef HBF_ECC_H
#define HBF_ECC_H

#include <cmath>
#include <cstdint>
#include <map>

struct hbf_ecc_config_t {
  bool enabled;
  unsigned oob_bytes_per_page;       // LDPC parity bytes per 4 KiB page (e.g. 512 B)
  unsigned hard_decode_ticks;        // Base hard-decision LDPC decode latency (ticks)
  unsigned soft_decode_ticks;        // Extra soft-decision LDPC latency per retry step
  unsigned max_retries;              // Max read-retry voltage shifts (e.g. 4)
  double base_rber;                  // Fresh-die baseline RBER (e.g. 1e-4)
  double pec_rber_coeff;             // RBER increase per 1000 P/E cycles (e.g. 3.5e-4)
  double read_disturb_rber_coeff;    // RBER increase per 1e6 block reads (e.g. 4.0e-4)
  double temp_ref_c;                 // Reference temperature in C (e.g. 45.0 C)
  double temp_doubling_c;            // RBER doubles every dT degrees above ref (e.g. 25.0 C)
  double hard_correct_rber;          // Max RBER handled cleanly by hard-decision LDPC (e.g. 1.2e-3)
  double soft_step_rber;             // Additional RBER margin per retry/soft-LDPC step (e.g. 6.0e-4)
  unsigned long long reclaim_reads;  // Block read-disturb threshold triggering Read Reclaim
  unsigned initial_pec;              // Starting PEC age for aging-sensitivity sweeps
};

static inline hbf_ecc_config_t hbf_default_ecc_config() {
  hbf_ecc_config_t c = {};
  c.enabled = false;
  c.oob_bytes_per_page = 512;
  c.hard_decode_ticks = 100;
  c.soft_decode_ticks = 250;
  c.max_retries = 4;
  c.base_rber = 1.5e-4;
  c.pec_rber_coeff = 3.5e-4;
  c.read_disturb_rber_coeff = 4.0e-4;
  c.temp_ref_c = 45.0;
  c.temp_doubling_c = 25.0;
  c.hard_correct_rber = 1.2e-3;
  c.soft_step_rber = 6.0e-4;
  c.reclaim_reads = 1000000ull;
  c.initial_pec = 0;
  return c;
}

struct hbf_ecc_outcome_t {
  unsigned extra_sense_retries;  // Additional NAND sensing passes required
  unsigned decode_ticks;         // Total LDPC decode ticks (hard + soft)
  unsigned tsv_total_bytes;      // User page bytes + OOB parity bytes
  double rber;                   // Effective RBER at read time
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
  }

  void configure(const hbf_ecc_config_t &cfg) { m_cfg = cfg; }
  bool enabled() const { return m_cfg.enabled; }
  const hbf_ecc_config_t &config() const { return m_cfg; }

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

  // Deterministic physical RBER estimate as a function of PEC, read disturb,
  // and current NAND stack temperature (Arrhenius-style exponential factor).
  double compute_rber(unsigned pec, unsigned long long block_reads,
                      double temp_c) const {
    double wear_term = m_cfg.pec_rber_coeff * ((double)pec / 1000.0);
    double rd_term =
        m_cfg.read_disturb_rber_coeff * ((double)block_reads / 1e6);
    double base = m_cfg.base_rber + wear_term + rd_term;
    double dt = temp_c - m_cfg.temp_ref_c;
    double temp_factor =
        (dt > 0.0 && m_cfg.temp_doubling_c > 0.0)
            ? std::pow(2.0, dt / m_cfg.temp_doubling_c)
            : 1.0;
    return base * temp_factor;
  }

  // Evaluate ECC decode & Read Retry outcome for one 4 KiB NAND page sense.
  hbf_ecc_outcome_t evaluate_read(unsigned long long block_key,
                                  unsigned page_bytes, double temp_c) {
    hbf_ecc_outcome_t out = {};
    out.tsv_total_bytes = page_bytes;
    if (!m_cfg.enabled) {
      return out;
    }

    unsigned long long reads = ++m_block_reads[block_key];
    unsigned pec = get_block_pec(block_key);
    double rber = compute_rber(pec, reads, temp_c);

    // Deterministic lightweight per-page variation (+/- 25%) to capture
    // page-to-page wordline / cell-threshold dispersion without heavy RNG cost.
    double u = next_unit();
    double jitter = 0.75 + 0.50 * u;
    double eff_rber = rber * jitter;

    out.rber = eff_rber;
    out.tsv_total_bytes = page_bytes + m_cfg.oob_bytes_per_page;
    out.decode_ticks = m_cfg.hard_decode_ticks;
    n_reads_checked++;
    m_sum_rber += eff_rber;
    if (eff_rber > m_max_rber) m_max_rber = eff_rber;

    if (m_cfg.reclaim_reads > 0 && reads >= m_cfg.reclaim_reads) {
      out.reclaim_triggered = true;
      n_reclaim_triggers++;
      // Reset counter after scheduling reclaim to avoid recounting every read
      m_block_reads[block_key] = 0;
    }

    if (eff_rber <= m_cfg.hard_correct_rber) {
      n_hard_pass++;
      return out;
    }

    // Hard-decision LDPC failed -> escalate through Read Retry + Soft-LDPC
    double excess = eff_rber - m_cfg.hard_correct_rber;
    double step = m_cfg.soft_step_rber > 0.0 ? m_cfg.soft_step_rber : 5e-4;
    unsigned needed = (unsigned)std::ceil(excess / step);
    if (needed == 0) needed = 1;
    if (needed > m_cfg.max_retries) {
      out.extra_sense_retries = m_cfg.max_retries;
      out.uncorrectable = true;
      n_uncorrectable++;
    } else {
      out.extra_sense_retries = needed;
    }
    out.soft_ldpc_used = true;
    out.decode_ticks =
        m_cfg.hard_decode_ticks + out.extra_sense_retries * m_cfg.soft_decode_ticks;
    n_retry_events++;
    n_total_retry_passes += out.extra_sense_retries;
    n_soft_ldpc_invocations++;
    return out;
  }

  double avg_rber() const {
    return n_reads_checked > 0 ? (m_sum_rber / (double)n_reads_checked) : 0.0;
  }
  double max_rber() const { return m_max_rber; }

  // Public statistics
  unsigned long long n_reads_checked;
  unsigned long long n_hard_pass;
  unsigned long long n_retry_events;
  unsigned long long n_total_retry_passes;
  unsigned long long n_soft_ldpc_invocations;
  unsigned long long n_reclaim_triggers;
  unsigned long long n_uncorrectable;

 private:
  double next_unit() {
    // SplitMix64 deterministic PRNG
    uint64_t z = (m_rng_state += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    z = z ^ (z >> 31);
    return (double)(z >> 11) * (1.0 / 9007199254740992.0);
  }

  hbf_ecc_config_t m_cfg;
  std::map<unsigned long long, unsigned long long> m_block_reads;
  std::map<unsigned long long, unsigned> m_block_pec;
  double m_sum_rber;
  double m_max_rber;
  uint64_t m_rng_state;
};

#endif  // HBF_ECC_H
