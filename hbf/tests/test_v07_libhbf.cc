// Unit tests for HBF v0.7.0 Standalone Event-Driven Kernel (libhbf)
#include <cassert>
#include <cmath>
#include <cstdio>
#include <vector>

#include "libhbf.h"

static void test_ocp_speed_grade_calibration() {
  struct Case { uint32_t sg; uint32_t ch; double nominal_tbps; };
  Case cases[] = {
    {1, 8,  0.384},
    {2, 16, 1.536},
    {3, 16, 3.072},
  };
  for (const auto &cs : cases) {
    libhbf::DeviceConfig cfg;
    cfg.speed_grade = cs.sg;
    cfg.num_channels = cs.ch;
    cfg.banks_per_channel = 16;
    cfg.planes_per_bank = 8;
    cfg.tsv_buses_per_channel = 2;
    cfg.tsv_bw_gbps_per_bus = 128.0;
    cfg.t_r_ns = 2000.0;  // 2 us sensing (OCP saturation benchmark)
    cfg.enable_dual_latch = false;
    cfg.max_active_planes_total = cs.ch * 128;

    libhbf::HbfDevice dev(cfg);
    // Keep 64 pages in flight per channel for 8 waves -> saturates UCIe-A Format-6 RX
    uint32_t pages_per_wave = cs.ch * 64;
    uint32_t total_pages = pages_per_wave * 8;
    double t_first_done = 1e30, t_last_done = 0.0;
    uint64_t completed = 0;

    for (uint32_t i = 0; i < total_pages; ++i) {
      libhbf::Request req;
      req.addr = (uint64_t)i * 4096ull;
      req.bytes = 4096;
      req.op = libhbf::OpType::READ;
      req.arrival_ns = 0.0;
      dev.submit(req, [&](const libhbf::Completion &c) {
        if (completed >= pages_per_wave) {  // steady-state window after warmup wave
          if (c.complete_ns < t_first_done) t_first_done = c.complete_ns;
          if (c.complete_ns > t_last_done) t_last_done = c.complete_ns;
        }
        completed++;
      });
    }
    dev.run_all();
    assert(completed == total_pages);
    double steady_bytes = (double)(total_pages - pages_per_wave) * 4096.0;
    double steady_ns = t_last_done - t_first_done;
    double tbps = (steady_bytes / steady_ns) * 1e-3;  // B/ns = GB/s -> *1e-3 = TB/s
    double err_pct = (tbps - cs.nominal_tbps) / cs.nominal_tbps * 100.0;
    printf("  [PASS] libhbf SG%u (%uch): %.4f TB/s vs %.3f TB/s OCP (err=%.2f%%)\n",
           cs.sg, cs.ch, tbps, cs.nominal_tbps, err_pct);
    assert(std::fabs(err_pct) < 3.0);
  }
}

static void test_dual_latch_and_zone_swap() {
  libhbf::DeviceConfig cfg;
  cfg.num_channels = 4;
  cfg.t_r_ns = 15000.0;
  cfg.t_latch_hit_ns = 181.0;
  cfg.enable_dual_latch = true;

  libhbf::HbfDevice dev(cfg);
  assert(dev.lookup_physical_zone(0, 5) == 5);
  assert(dev.swap_zones(0, 5, 72));
  assert(dev.lookup_physical_zone(0, 5) == 72);
  assert(dev.lookup_physical_zone(0, 72) == 5);

  double lat1 = 0.0, lat2 = 0.0;
  bool hit1 = false, hit2 = false;
  libhbf::Request r1{1, 4096ull * 100, 4096, libhbf::OpType::READ, 0.0, 0};
  dev.submit(r1, [&](const libhbf::Completion &c) {
    lat1 = c.complete_ns - c.arrival_ns;
    hit1 = c.latch_hit;
  });
  dev.run_all();
  assert(!hit1 && lat1 >= 15000.0);

  // Repeat read to same page -> Dual Latch hit (~181 ns + RX, bypasses 15 us tR!)
  libhbf::Request r2{2, 4096ull * 100, 4096, libhbf::OpType::READ, dev.now_ns() + 10.0, 0};
  dev.submit(r2, [&](const libhbf::Completion &c) {
    lat2 = c.complete_ns - c.arrival_ns;
    hit2 = c.latch_hit;
  });
  dev.run_all();
  assert(hit2 && lat2 < 1000.0);
  assert(dev.stats().latch_hits == 1);
  assert(dev.stats().zone_swaps == 1);
  printf("  [PASS] Dual-latch hit (%.1f ns vs %.1f ns miss) & O(1) zone swap\n", lat2, lat1);
}

static void test_bounded_program_suspend() {
  libhbf::DeviceConfig cfg;
  cfg.num_channels = 1;
  cfg.banks_per_channel = 1;
  cfg.planes_per_bank = 1;  // force all ops onto 1 plane to test preemption directly
  cfg.t_r_ns = 15000.0;
  cfg.t_prog_ns = 400000.0;
  cfg.t_susp_ns = 10000.0;
  cfg.t_res_ns = 10000.0;
  cfg.min_prog_slice_ns = 10000.0;
  cfg.max_suspends_per_prog = 4;
  cfg.prog_suspend_enabled = true;
  cfg.write_aggregation_enabled = false;
  cfg.enable_dual_latch = false;

  libhbf::HbfDevice dev(cfg);
  double w_done = 0.0, r_done = 0.0;
  dev.submit(libhbf::Request{1, 0, 4096, libhbf::OpType::WRITE, 0.0, 0},
             [&](const libhbf::Completion &c) { w_done = c.complete_ns; });
  // Read arrives 2000 ns after write start (before 10 us min_prog_slice -> timer fires at 10 us!)
  dev.submit(libhbf::Request{2, 4096, 4096, libhbf::OpType::READ, 2000.0, 0},
             [&](const libhbf::Completion &c) { r_done = c.complete_ns; });
  dev.run_all();

  auto st = dev.stats();
  assert(st.prog_suspends == 1 && st.prog_resumes == 1);
  // Read must preempt write and finish around ~35 us (10us slice + 10us susp + 15us tR), far below 400 us!
  assert(r_done < 60000.0);
  // Write finishes around 400 us + 10 us susp + 15 us read + 10 us res = ~435 us
  assert(w_done > 420000.0 && w_done < 460000.0);
  printf("  [PASS] Bounded Program Suspend (read@%.1f us, resumed write@%.1f us)\n",
         r_done / 1000.0, w_done / 1000.0);
}

static void test_ecc_and_ocp_severe_axi_halt() {
  libhbf::DeviceConfig cfg;
  cfg.num_channels = 16;
  cfg.t_r_ns = 2000.0;  // 2 us high-BW sensing -> sustained >2 TB/s thermal load
  cfg.enable_dual_latch = false;
  cfg.ecc.enabled = true;
  cfg.ecc.initial_pec = 2500;
  cfg.ecc.retention_hours = 48.0;
  cfg.thermal.enabled = true;
  cfg.thermal.ambient_c = 40.0;
  cfg.thermal.initial_temp_c = 80.0;
  cfg.thermal.gpu_coupling_c = 22.0;
  cfg.thermal.r_th_c_per_w = 1.0;
  cfg.thermal.c_th_j_per_c = 0.0001;  // tau = 100 us for fast unit test
  cfg.thermal.t_light_c = 70.0;
  cfg.thermal.t_heavy_c = 85.0;
  cfg.thermal.t_critical_c = 98.0;
  cfg.thermal.hysteresis_c = 2.0;
  cfg.thermal.severe_halts_axi_ready = true;
  cfg.thermal_poll_ns = 2000.0;

  libhbf::HbfDevice dev(cfg);
  uint64_t done = 0;
  // Submit sustained high-BW read traffic (~2.0 TB/s = 1 read per 2.0 ns -> sustained >45 W -> >85 C)
  const uint32_t N = 120000;
  for (uint32_t i = 0; i < N; ++i) {
    dev.submit(libhbf::Request{i + 1, (uint64_t)i * 4096ull, 4096,
                               libhbf::OpType::READ, (double)i * 2.0, 0},
               [&](const libhbf::Completion &) { done++; });
  }
  dev.run_all();
  assert(done == N);
  auto st = dev.stats();
  printf("  [INFO] ECC+Thermal: peakT=%.2f C, peakP=%.2f W, cattrip=%llu, halts=%llu, rber=%.4e\n",
         st.peak_temp_c, st.peak_power_w, (unsigned long long)st.cattrip_assertions,
         (unsigned long long)st.severe_axi_halts, st.avg_rber);
  assert(st.peak_temp_c >= 85.0);
  assert(st.cattrip_assertions >= 1);
  assert(st.severe_axi_halts > 0);
  assert(st.avg_rber > 1e-3);
  uint64_t soft = st.ldpc_level_counts[1] + st.ldpc_level_counts[2] +
                  st.ldpc_level_counts[3] + st.ldpc_level_counts[4];
  assert(soft > 0);
  printf("  [PASS] ECC progressive levels + OCP Severe AXI Ready halt (halts=%llu, peak=%.1f C, soft=%llu)\n",
         (unsigned long long)st.severe_axi_halts, st.peak_temp_c, (unsigned long long)soft);
}

int main() {
  test_ocp_speed_grade_calibration();
  test_dual_latch_and_zone_swap();
  test_bounded_program_suspend();
  test_ecc_and_ocp_severe_axi_halt();
  printf("test_v07_libhbf: ALL PASSED\n");
  return 0;
}
