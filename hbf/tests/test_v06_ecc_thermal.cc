// Unit tests for HBF v0.7.0 Literature-Grounded RBER-LDPC & OCP Table 34 Thermal Control
#include <cassert>
#include <cmath>
#include <cstdio>
#include "hbf_ecc.h"
#include "hbf_thermal.h"

static void test_ecc_disabled_passthrough() {
  hbf_ecc_model_t ecc;
  assert(!ecc.enabled());
  hbf_ecc_outcome_t out = ecc.evaluate_read(1, 4096, 85.0);
  assert(out.tsv_total_bytes == 4096);
  assert(out.extra_sense_retries == 0);
  assert(out.decode_ticks == 0);
  assert(!out.soft_ldpc_used);
  assert(!out.reclaim_triggered);
  assert(ecc.n_reads_checked == 0);
}

static void test_ecc_layered_physics_and_progressive_ldpc() {
  hbf_ecc_config_t cfg = hbf_default_ecc_config();
  cfg.enabled = true;
  cfg.oob_bytes_per_page = 512;
  cfg.hard_decode_ticks = 100;
  cfg.soft_decode_ticks = 350;
  cfg.initial_pec = 0;

  // Fresh die at 45 C: RBER ~1.5e-4 << 1.5e-3 hard capability -> almost all L0 hard pass
  hbf_ecc_model_t fresh;
  fresh.configure(cfg);
  for (int i = 0; i < 400; ++i) {
    hbf_ecc_outcome_t o = fresh.evaluate_read(10, 4096, 45.0);
    assert(o.tsv_total_bytes == 4608);
    assert(o.decode_ticks >= 100);
  }
  assert(fresh.n_level_counts[0] >= 395);
  assert(fresh.n_uncorrectable == 0);

  // Arrhenius acceleration factor increases strictly with temperature (JEDEC JESD218)
  assert(fresh.arrhenius_factor(85.0) > fresh.arrhenius_factor(65.0));
  assert(fresh.arrhenius_factor(65.0) > fresh.arrhenius_factor(45.0));
  assert(fresh.arrhenius_factor(45.0) > fresh.arrhenius_factor(30.0));

  // Layer-1 NAND RBER rises with PEC wear + Arrhenius retention temp -> triggers Layer-2
  // temperature-independent progressive LDPC levels (2/3/5/7-level soft sensing).
  cfg.initial_pec = 2500;
  cfg.retention_hours = 48.0;
  hbf_ecc_model_t aged_cool, aged_hot;
  aged_cool.configure(cfg);
  aged_hot.configure(cfg);
  for (int i = 0; i < 600; ++i) {
    aged_cool.evaluate_read(20, 4096, 45.0);
    aged_hot.evaluate_read(20, 4096, 85.0);
  }
  assert(aged_hot.avg_rber() > aged_cool.avg_rber() * 2.0);
  assert(aged_hot.n_retry_events > aged_cool.n_retry_events);
  assert(aged_hot.n_total_retry_passes > aged_cool.n_total_retry_passes);
  unsigned long long hot_soft = aged_hot.n_level_counts[1] + aged_hot.n_level_counts[2] +
                                aged_hot.n_level_counts[3] + aged_hot.n_level_counts[4];
  assert(hot_soft > 0);
  assert(aged_hot.n_soft_ldpc_invocations == aged_hot.n_retry_events);
}

static void test_ecc_read_disturb_and_erase() {
  hbf_ecc_config_t cfg = hbf_default_ecc_config();
  cfg.enabled = true;
  cfg.reclaim_reads = 50;
  cfg.initial_pec = 100;

  hbf_ecc_model_t ecc;
  ecc.configure(cfg);
  unsigned long long bkey = (3ull << 32) | 7ull;
  assert(ecc.get_block_pec(bkey) == 100);

  bool saw_reclaim = false;
  for (int i = 0; i < 50; ++i) {
    hbf_ecc_outcome_t o = ecc.evaluate_read(bkey, 4096, 45.0);
    if (o.reclaim_triggered) saw_reclaim = true;
  }
  assert(saw_reclaim);
  assert(ecc.n_reclaim_triggers == 1);
  assert(ecc.get_block_reads(bkey) == 0);

  ecc.evaluate_read(bkey, 4096, 45.0);
  assert(ecc.get_block_reads(bkey) == 1);
  ecc.on_block_erase(bkey);
  assert(ecc.get_block_reads(bkey) == 0);
  assert(ecc.get_block_pec(bkey) == 101);
}

static void test_thermal_disabled_passthrough() {
  hbf_thermal_model_t th;
  assert(!th.enabled());
  assert(!th.cattrip_asserted());
  assert(!th.axi_ready_deasserted());
  assert(th.effective_max_active(64) == 64);
  th.record_read_page(2, 2);
  th.advance(5000);
  assert(th.state() == HBF_THERM_NORMAL);
  assert(th.n_state_transitions == 0);
}

static void test_thermal_ocp_table34_4state_and_cattrip() {
  hbf_thermal_config_t cfg = hbf_default_thermal_config();
  cfg.enabled = true;
  cfg.ambient_c = 40.0;
  cfg.initial_temp_c = 55.0;
  cfg.gpu_coupling_c = 20.0;  // base floor = 60 C
  cfg.r_th_c_per_w = 1.0;
  cfg.c_th_j_per_c = 0.005;   // tau = 5 ms for fast unit test
  cfg.idle_power_w = 5.0;
  cfg.t_light_c = 70.0;       // LTT
  cfg.t_heavy_c = 85.0;       // STT -> CATTRIP=1 & AXI Ready=0
  cfg.t_critical_c = 95.0;    // Shutdown
  cfg.hysteresis_c = 2.0;
  cfg.scale_light = 0.60;
  cfg.severe_halts_axi_ready = true;
  cfg.update_interval_ticks = 1000;

  hbf_thermal_model_t th;
  th.configure(cfg, 1000.0);
  assert(th.state() == HBF_THERM_NORMAL);
  assert(!th.cattrip_asserted());
  assert(!th.axi_ready_deasserted());
  assert(th.effective_max_active(64) == 64);

  bool saw_light = false, saw_severe = false, saw_shutdown = false;
  for (int step = 0; step < 30000; ++step) {
    for (int r = 0; r < 650; ++r) {
      th.record_read_page(0, 0);
      th.record_ucie_wire_bytes(5461);
    }
    th.advance(1000);
    if (th.state() == HBF_THERM_LIGHT) {
      saw_light = true;
      assert(th.mmio_0018_sticky());
      assert(!th.cattrip_asserted());
      assert(!th.axi_ready_deasserted());
      assert(th.effective_max_active(64) == 38);
    }
    if (th.state() == HBF_THERM_SEVERE) {
      saw_severe = true;
      assert(th.cattrip_asserted());
      assert(th.axi_ready_deasserted());
    }
    if (th.state() == HBF_THERM_SHUTDOWN) {
      saw_shutdown = true;
      assert(th.cattrip_asserted());
      assert(th.axi_ready_deasserted());
      assert(th.shutdown_triggered());
      break;
    }
  }
  assert(saw_light && saw_severe && saw_shutdown);
  assert(th.n_cattrip_assertions >= 1);
  assert(th.n_axi_ready_stall_ticks > 0);
  assert(th.peak_temperature_c() >= 95.0);

  bool held_severe_hyst = false;
  for (int step = 0; step < 50000; ++step) {
    th.advance(1000);
    if (th.temperature_c() < 85.0 && th.temperature_c() >= 83.0 &&
        th.state() == HBF_THERM_SEVERE) {
      held_severe_hyst = true;
      assert(th.axi_ready_deasserted());
    }
    if (th.state() == HBF_THERM_NORMAL) break;
  }
  assert(held_severe_hyst);
  assert(th.state() == HBF_THERM_NORMAL);
  assert(!th.cattrip_asserted());
  assert(!th.axi_ready_deasserted());
  assert(th.cattrip_sticky());

  th.load_external_rc_params(0.85, 0.20, 15.0);
  th.record_read_page(1, 1);
  th.advance_ns(10000.0);
  assert(th.total_energy_j() > 0.0);
}

int main() {
  test_ecc_disabled_passthrough();
  test_ecc_layered_physics_and_progressive_ldpc();
  test_ecc_read_disturb_and_erase();
  test_thermal_disabled_passthrough();
  test_thermal_ocp_table34_4state_and_cattrip();
  printf("test_v06_ecc_thermal: ALL PASSED\n");
  return 0;
}
