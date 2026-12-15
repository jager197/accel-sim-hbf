// Regression test for same-page RAW ordering in hbf_controller_t:
//   Case 1 (legacy path, hbf_pending_forwarding=false):
//     w1 in m_mshr[P], w2 in m_write_buffer[P], r1 arrives ->
//     r1 MUST wait behind w2 (strict w1 < w2 <= r1), NEVER attach to stale w1!
//   Case 2 (legacy path, r0 in m_mshr[P], w2 in m_write_buffer[P], r1 arrives):
//     r1 MUST wait behind w2 (strict r0 < w2 <= r1), NEVER coalesce onto r0!
//   Case 3 (OCP Pending Write Forwarding, hbf_pending_forwarding=true):
//     w1 in m_mshr[P], w2 in m_write_buffer[P] (offset 0..63),
//     r_hit (offset 0..63) forwards directly from w2 without flushing w2,
//     r_miss (offset 64..127) returns OCP 0xA without flushing w2,
//     and w2 still drains cleanly after w1 completes.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

#include "gpu-sim.h"
#include "hbf_controller.h"
#include "mem_fetch.h"

// Minimal stubs for GPGPU-Sim symbols referenced by hbf_controller.cc / headers.
linear_to_raw_address_translation::linear_to_raw_address_translation() {}
unsigned cache_config::set_index(new_addr_type) const { return 0; }
unsigned l2_cache_config::set_index(new_addr_type) const { return 0; }

mem_fetch::mem_fetch(const mem_access_t &access, const warp_inst_t *inst,
                     unsigned long long streamID, unsigned ctrl_size,
                     unsigned wid, unsigned sid, unsigned tpc,
                     const memory_config *config, unsigned long long cycle,
                     mem_fetch *original_mf, mem_fetch *original_wr_mf)
    : m_access(access) {
  m_request_uid = 0;
  m_sid = sid;
  m_tpc = tpc;
  m_wid = wid;
  m_type = access.is_write() ? WRITE_REQUEST : READ_REQUEST;
  m_timestamp = cycle;
  m_timestamp2 = 0;
  m_status = MEM_FETCH_INITIALIZED;
  m_status_change = cycle;
  m_mem_config = config;
  m_data_size = access.get_size();
  m_ctrl_size = ctrl_size;
  (void)original_mf;
  (void)original_wr_mf;
  m_streamID = streamID;
  (void)inst;
}
mem_fetch::~mem_fetch() {}
cache_stats::cache_stats() {}
unsigned LOGB2(unsigned v) { unsigned r = 0; while (v >>= 1) ++r; return r; }
void shader_core_config::set_pipeline_latency() {}
void mem_access_t::init(gpgpu_context *) { m_uid = 0; }
gpgpu_t::gpgpu_t(const gpgpu_functional_sim_config &config, gpgpu_context *ctx)
    : m_function_model_config(config), gpgpu_ctx(ctx) {}
struct test_gpgpu_sim : public gpgpu_sim {
  test_gpgpu_sim(const gpgpu_sim_config &c) : gpgpu_sim(c, NULL) {}
  void createSIMTCluster() override {}
};
gpgpu_sim::gpgpu_sim(const gpgpu_sim_config &config, gpgpu_context *ctx)
    : gpgpu_t(config, ctx), m_config(config) {
  gpu_sim_cycle = 0;
  gpu_tot_sim_cycle = 0;
}



static mem_fetch *make_req(new_addr_type addr, unsigned size, bool is_write,
                           const memory_config *cfg, unsigned long long cyc) {
  mem_access_byte_mask_t mask;
  unsigned off = (unsigned)(addr % MAX_MEMORY_ACCESS_SIZE);
  for (unsigned i = 0; i < size && (off + i) < MAX_MEMORY_ACCESS_SIZE; ++i) {
    mask.set(off + i);
  }
  mem_access_sector_mask_t smask;
  smask.set(0);
  mem_access_t acc(is_write ? GLOBAL_ACC_W : GLOBAL_ACC_R, addr, size, is_write,
                   active_mask_t(), mask, smask, NULL);
  return new mem_fetch(acc, NULL, 0, 8, 0, 0, 0, cfg, cyc);
}

static memory_config make_cfg(bool pending_forwarding) {
  memory_config cfg(NULL);
  cfg.gpgpu_dram_return_queue_size = 64;
  cfg.hbf_base_addr = 0x100000000ull;
  cfg.hbf_size = 64ull * 1024 * 1024;
  cfg.hbf_page_size = 4096;
  cfg.hbf_num_subarrays = 16;
  cfg.hbf_max_active = 16;
  cfg.hbf_num_channels = 1;
  cfg.hbf_channel_map = 0;
  cfg.hbf_placement_mode = 0;
  cfg.hbf_tR = 10;
  cfg.hbf_tPROG = 40;
  cfg.hbf_tBERS = 80;
  cfg.hbf_pages_per_block = 64;
  cfg.hbf_mshr_enabled = true;
  cfg.hbf_ftl_enabled = false;
  cfg.hbf_cache_entries = 0;
  cfg.hbf_cache_hit_latency = 2;
  cfg.hbf_max_outstanding = 128;
  cfg.hbf_max_outstanding_writes = 64;
  cfg.hbf_write_buffer_entries = 64;
  cfg.hbf_write_agg_timeout = 500;
  cfg.hbf_write_timeout_policy = 0;
  cfg.hbf_pending_forwarding = pending_forwarding;
  cfg.hbf_split_rw_queues = true;
  cfg.hbf_max_outstanding_reads = 128;
  cfg.hbf_speed_grade = 0;
  cfg.hbf_channel_bw_gbps = 1000.0;
  cfg.hbf_ecc_enabled = false;
  cfg.hbf_thermal_enabled = false;
  cfg.hbf_prog_suspend_enabled = false;
  cfg.hbf_trace_file = NULL;
  cfg.hbf_trace_level = 0;
  cfg.hbf_channel_map_file = NULL;
  cfg.hbf_read_mode = 0;
  cfg.hbf_read_agg_window = 0;
  cfg.hbf_read_agg_threshold = 4096;
  cfg.hbf_scheduler = 0;
  cfg.hbf_write_drain_high = 16;
  cfg.hbf_write_drain_maxwait = 100;
  cfg.hbf_dies_per_channel = 1;
  cfg.hbf_banks_per_channel = 16;
  cfg.hbf_planes_per_bank = 0;
  cfg.hbf_tsv_channels = 0;
  cfg.hbf_tsv_bw_gbps = 0.0;
  cfg.hbf_axi_ports = 1;
  cfg.hbf_ucie_link_overhead = 0.0;
  cfg.hbf_ecc_latency = 0;
  cfg.hbf_cmd_decode_latency = 0;
  cfg.hbf_allow_non_ocp_channels = false;
  return cfg;
}

static void test_legacy_w1_w2_r1_raw_ordering() {
  memory_config cfg = make_cfg(false);
  // Minimal zero-initialized gpgpu_sim storage (controller only reads gpu_sim_cycle/gpu_tot_sim_cycle)
  gpgpu_sim_config gcfg(NULL);
  test_gpgpu_sim gpu_obj(gcfg);
  gpgpu_sim *gpu = &gpu_obj;

  hbf_controller_t ctrl(0, &cfg, NULL, NULL, gpu);
  const new_addr_type base = cfg.hbf_base_addr + 4096 * 7;

  // Step 1: Push w1 and flush it into m_mshr[P] via timeout/idle drain so w1 is actively programming.
  mem_fetch *w1 = make_req(base + 0, 64, true, &cfg, 1);
  gpu->gpu_sim_cycle = 1;
  ctrl.push(w1);
  // Advance 105 ticks so idle drain flushes w1 into m_mshr and begins PROGRAM (tPROG=40)
  for (int t = 0; t < 106; ++t) {
    gpu->gpu_sim_cycle++;
    ctrl.cycle();
    assert(ctrl.return_queue_top() == NULL);
  }

  // Step 2: While w1 is in-flight in m_mshr[P], push newer w2 to the SAME page -> sits in m_write_buffer[P].
  mem_fetch *w2 = make_req(base + 0, 64, true, &cfg, gpu->gpu_sim_cycle);
  ctrl.push(w2);

  // Step 3: Push r1 and r2 to the SAME page while w1 is in m_mshr and w2 is in m_write_buffer.
  mem_fetch *r1 = make_req(base + 0, 64, false, &cfg, gpu->gpu_sim_cycle);
  mem_fetch *r2 = make_req(base + 0, 64, false, &cfg, gpu->gpu_sim_cycle);
  ctrl.push(r1);
  ctrl.push(r2);

  // que_length() must account for waiting reads as well as w1 and w2.
  assert(ctrl.que_length() >= 4);

  std::map<mem_fetch *, unsigned long long> done_cycle;
  for (int t = 0; t < 500 && done_cycle.size() < 4; ++t) {
    gpu->gpu_sim_cycle++;
    ctrl.cycle();
    while (mem_fetch *mf = ctrl.return_queue_pop()) {
      assert(done_cycle.find(mf) == done_cycle.end());
      done_cycle[mf] = gpu->gpu_sim_cycle;
    }
  }
  assert(done_cycle.size() == 4);
  // CRITICAL INVARIANT: w1 completes first; w2 starts after w1; r1 and r2 MUST NOT complete with w1!
  assert(done_cycle[w1] < done_cycle[w2]);
  assert(done_cycle[r1] >= done_cycle[w2]);
  assert(done_cycle[r2] >= done_cycle[w2]);
  assert(done_cycle[r1] > done_cycle[w1]);
  assert(done_cycle[w2] - done_cycle[w1] >= cfg.hbf_tPROG);
  assert(!ctrl.has_work());
  assert(ctrl.que_length() == 0);

  delete w1; delete w2; delete r1; delete r2;
  printf("  [PASS] legacy w1 -> w2 -> r1,r2 strict RAW ordering (w1@%llu, w2@%llu, r1@%llu)\n",
         done_cycle[w1], done_cycle[w2], done_cycle[r1]);
}

static void test_legacy_r0_w2_r1_ordering() {
  memory_config cfg = make_cfg(false);
  gpgpu_sim_config gcfg(NULL);
  test_gpgpu_sim gpu_obj(gcfg);
  gpgpu_sim *gpu = &gpu_obj;
  hbf_controller_t ctrl(0, &cfg, NULL, NULL, gpu);
  const new_addr_type base = cfg.hbf_base_addr + 4096 * 9;

  // r0 in-flight in m_mshr[P]
  gpu->gpu_sim_cycle = 1;
  mem_fetch *r0 = make_req(base, 64, false, &cfg, 1);
  ctrl.push(r0);
  gpu->gpu_sim_cycle++;
  ctrl.cycle();  // starts READ (tR=10)

  // w2 arrives in write buffer, followed by r1
  mem_fetch *w2 = make_req(base, 64, true, &cfg, gpu->gpu_sim_cycle);
  mem_fetch *r1 = make_req(base, 64, false, &cfg, gpu->gpu_sim_cycle);
  ctrl.push(w2);
  ctrl.push(r1);

  std::map<mem_fetch *, unsigned long long> done_cycle;
  for (int t = 0; t < 400 && done_cycle.size() < 3; ++t) {
    gpu->gpu_sim_cycle++;
    ctrl.cycle();
    while (mem_fetch *mf = ctrl.return_queue_pop()) {
      done_cycle[mf] = gpu->gpu_sim_cycle;
    }
  }
  assert(done_cycle.size() == 3);
  // r1 must NOT coalesce onto stale r0; it must wait for w2!
  assert(done_cycle[r0] < done_cycle[w2]);
  assert(done_cycle[r1] >= done_cycle[w2]);
  assert(!ctrl.has_work());

  delete r0; delete w2; delete r1;
  printf("  [PASS] legacy r0 -> w2 -> r1 strict RAW ordering (r0@%llu, w2@%llu, r1@%llu)\n",
         done_cycle[r0], done_cycle[w2], done_cycle[r1]);
}

static void test_ocp_pending_write_forwarding() {
  memory_config cfg = make_cfg(true);
  gpgpu_sim_config gcfg(NULL);
  test_gpgpu_sim gpu_obj(gcfg);
  gpgpu_sim *gpu = &gpu_obj;
  hbf_controller_t ctrl(0, &cfg, NULL, NULL, gpu);
  const new_addr_type base = cfg.hbf_base_addr + 4096 * 11;

  gpu->gpu_sim_cycle = 1;
  mem_fetch *w1 = make_req(base + 0, 64, true, &cfg, 1);
  ctrl.push(w1);
  for (int t = 0; t < 106; ++t) {
    gpu->gpu_sim_cycle++;
    ctrl.cycle();
  }
  // w1 is in-flight; w2 writes bytes [0..63] into write buffer
  mem_fetch *w2 = make_req(base + 0, 64, true, &cfg, gpu->gpu_sim_cycle);
  ctrl.push(w2);

  // Covered read [0..63] forwards directly from w2; uncovered read [64..127] returns 0xA
  mem_fetch *r_hit = make_req(base + 0, 64, false, &cfg, gpu->gpu_sim_cycle);
  mem_fetch *r_miss = make_req(base + 64, 64, false, &cfg, gpu->gpu_sim_cycle);
  ctrl.push(r_hit);
  ctrl.push(r_miss);
  assert(ctrl.pending_write_forwards() == 1);
  assert(ctrl.pending_missing_0xA() == 1);

  std::map<mem_fetch *, unsigned long long> done_cycle;
  for (int t = 0; t < 800 && done_cycle.size() < 4; ++t) {
    gpu->gpu_sim_cycle++;
    ctrl.cycle();
    while (mem_fetch *mf = ctrl.return_queue_pop()) {
      done_cycle[mf] = gpu->gpu_sim_cycle;
    }
  }
  assert(done_cycle.size() == 4);
  // Forwarded replies return quickly without waiting for w1/w2 NAND program
  assert(done_cycle[r_hit] < done_cycle[w1]);
  assert(done_cycle[r_miss] < done_cycle[w1]);
  assert(done_cycle[w1] < done_cycle[w2]);
  assert(!ctrl.has_work());

  delete w1; delete w2; delete r_hit; delete r_miss;
  printf("  [PASS] OCP Pending Write Forwarding (0xA) alongside in-flight w1\n");
}

int main() {
  test_legacy_w1_w2_r1_raw_ordering();
  test_legacy_r0_w2_r1_ordering();
  test_ocp_pending_write_forwarding();
  printf("test_raw_ordering: ALL PASSED\n");
  return 0;
}
