// Unit tests for HBF v0.6.0 LDPC ECC / RBER / Read Retry & Power / RC Thermal Throttling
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

static void test_ecc_fresh_vs_aged_and_temp() {
  hbf_ecc_config_t cfg = hbf_default_ecc_config();
  cfg.enabled = true;
  cfg.oob_bytes_per_page = 512;
  cfg.hard_decode_ticks = 100;
  cfg.soft_decode_ticks = 250;
  cfg.initial_pec = 0;

  hbf_ecc_model_t fresh;
  fresh.configure(cfg);
  for (int i = 0; i < 200; ++i) {
    hbf_ecc_outcome_t o = fresh.evaluate_read(10, 4096, 45.0);
    assert(o.tsv_total_bytes == 4608);
    assert(o.extra_sense_retries == 0);
    assert(o.decode_ticks == 100);
    assert(!o.soft_ldpc_used);
  }
  assert(fresh.n_hard_pass == 200);
  assert(fresh.n_retry_events == 0);

  // Aged + hot stack: RBER crosses hard_correct_rber -> Read Retry + soft-LDPC
  cfg.initial_pec = 2000;
  hbf_ecc_model_t aged_cool, aged_hot;
  aged_cool.configure(cfg);
  aged_hot.configure(cfg);
  for (int i = 0; i < 500; ++i) {
    aged_cool.evaluate_read(20, 4096, 50.0);
    aged_hot.evaluate_read(20, 4096, 85.0);
  }
  assert(aged_hot.avg_rber() > aged_cool.avg_rber() * 2.0);
  assert(aged_hot.n_retry_events > aged_cool.n_retry_events);
  assert(aged_hot.n_total_retry_passes > aged_cool.n_total_retry_passes);
  assert(aged_hot.n_soft_ldpc_invocations == aged_hot.n_retry_events);
  assert(aged_hot.n_total_retry_passes >= aged_hot.n_retry_events);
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
  assert(ecc.get_block_reads(bkey) == 0);  // reset after reclaim scheduled

  ecc.evaluate_read(bkey, 4096, 45.0);
  assert(ecc.get_block_reads(bkey) == 1);
  ecc.on_block_erase(bkey);
  assert(ecc.get_block_reads(bkey) == 0);
  assert(ecc.get_block_pec(bkey) == 101);
}

static void test_thermal_disabled_passthrough() {
  hbf_thermal_model_t th;
  assert(!th.enabled());
  assert(th.effective_max_active(64) == 64);
  th.record_read_page(2);
  th.advance(5000);
  assert(th.state() == HBF_THERM_NORMAL);
  assert(th.n_state_transitions == 0);
}

static void test_thermal_heating_4state_and_hysteresis() {
  hbf_thermal_config_t cfg = hbf_default_thermal_config();
  cfg.enabled = true;
  cfg.ambient_c = 40.0;
  cfg.initial_temp_c = 55.0;
  cfg.gpu_coupling_c = 20.0;  // base floor = 60 C
  cfg.r_th_c_per_w = 1.0;
  cfg.c_th_j_per_c = 0.005;   // small C_th -> tau = 5 ms for fast unit test
  cfg.idle_power_w = 5.0;
  cfg.t_light_c = 70.0;
  cfg.t_heavy_c = 80.0;
  cfg.t_critical_c = 88.0;
  cfg.hysteresis_c = 2.0;
  cfg.update_interval_ticks = 1000;  // 1 us @ 1000 MHz

  hbf_thermal_model_t th;
  th.configure(cfg, 1000.0);
  assert(th.state() == HBF_THERM_NORMAL);
  assert(th.effective_max_active(64) == 64);

  bool saw_light = false, saw_heavy = false, saw_crit = false;
  // Drive ~33 W dynamic load (~2 TB/s = 500 x 4KiB page reads per us -> ~33 uJ/us = 33 W)
  for (int step = 0; step < 30000; ++step) {
    for (int r = 0; r < 500; ++r) {
      th.record_read_page(0);
      th.record_ucie_wire_bytes(5461);  // 4 KiB @ 75% flit efficiency
    }
    th.advance(1000);                   // 1 us
    if (th.state() == HBF_THERM_LIGHT) {
      saw_light = true;
      assert(th.effective_max_active(64) == 48);
    }
    if (th.state() == HBF_THERM_HEAVY) {
      saw_heavy = true;
      assert(th.effective_max_active(64) == 25);
    }
    if (th.state() == HBF_THERM_CRITICAL) {
      saw_crit = true;
      assert(th.effective_max_active(64) == 9);
      break;
    }
  }
  assert(saw_light && saw_heavy && saw_crit);
  assert(th.peak_temperature_c() >= 88.0);
  assert(th.total_energy_j() > 0.0);

  // Now remove dynamic load and let it cool through hysteresis back to NORMAL
  // (steady-state idle equilibrium = 60 + ~5.5*1.0 ~ 65.5 C < 68 C).
  bool held_crit_in_hyst = false;
  for (int step = 0; step < 40000; ++step) {
    th.advance(1000);
    if (th.temperature_c() < 88.0 && th.temperature_c() >= 86.0 &&
        th.state() == HBF_THERM_CRITICAL) {
      held_crit_in_hyst = true;
    }
    if (th.state() == HBF_THERM_NORMAL) break;
  }
  assert(held_crit_in_hyst);
  assert(th.state() == HBF_THERM_NORMAL);
  assert(th.effective_max_active(64) == 64);
  assert(th.n_state_transitions >= 6);
}

int main() {
  test_ecc_disabled_passthrough();
  test_ecc_fresh_vs_aged_and_temp();
  test_ecc_read_disturb_and_erase();
  test_thermal_disabled_passthrough();
  test_thermal_heating_4state_and_hysteresis();
  printf("test_v06_ecc_thermal: ALL PASSED\n");
  return 0;
}
