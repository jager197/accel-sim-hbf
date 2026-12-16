// Unit tests for HBF v0.7.0 HBM-HBF Heterogeneous Memory Manager (HeteroMemMgr)
// Covers all three canonical GPU-HBF access paradigms (Flat, Virtual Memory Paging,
// Software Async Prefetch) and both physical packaging topologies (Beside, Cascaded).
#include <cassert>
#include <cstdio>
#include <vector>

#include "hbf_hetero.h"

static void test_three_paradigms_on_mixed_decode() {
  const uint32_t LAYERS = 4;
  const uint32_t PAGES_PER_LAYER = 256;
  const uint32_t KV_WRITES_PER_LAYER = 32;
  const double LAYER_COMPUTE_NS = 60000.0;  // 60 us per layer

  auto run_case = [&](libhbf::AccessParadigm paradigm,
                      libhbf::PackagingTopology topo,
                      bool kv_in_hbf,
                      double fault_ns,
                      double shootdown_ns,
                      double prefetch_acc) -> libhbf::HeteroStats {
    libhbf::HeteroConfig cfg;
    cfg.paradigm = paradigm;
    cfg.topology = topo;
    cfg.place_experts_in_hbf = true;
    cfg.place_kv_in_hbf = kv_in_hbf;
    cfg.page_size_bytes = 4096;
    cfg.hbm_page_frames = 512;  // holds ~2 layers -> forces real evictions & dirty swap-outs
    cfg.page_fault_service_ns = fault_ns;
    cfg.tlb_shootdown_ns = shootdown_ns;
    cfg.prefetch_buffer_blocks = 1024;
    cfg.interference_aware_hbm_sched = true;

    cfg.hbf.num_channels = 16;
    cfg.hbf.speed_grade = 3;
    cfg.hbf.t_r_ns = 15000.0;
    cfg.hbf.t_prog_ns = 200000.0;
    cfg.hbf.enable_dual_latch = false;
    cfg.hbf.prog_suspend_enabled = true;

    libhbf::HeteroMemMgr mgr(cfg);
    uint64_t completed = 0;
    uint64_t expected = 0;

    for (uint32_t l = 0; l < LAYERS; ++l) {
      double t_layer = (double)l * LAYER_COMPUTE_NS;
      if (paradigm == libhbf::AccessParadigm::ASYNC_PREFETCH && l + 1 < LAYERS) {
        uint32_t n_pf = (uint32_t)(PAGES_PER_LAYER * prefetch_acc);
        for (uint32_t p = 0; p < n_pf; ++p) {
          uint64_t addr = ((uint64_t)(l + 1) * 1024ull + p) * 4096ull;
          mgr.issue_prefetch(addr, 4096, t_layer + (double)p * 20.0);
        }
      }
      for (uint32_t p = 0; p < PAGES_PER_LAYER; ++p) {
        uint64_t blk_id = (p < PAGES_PER_LAYER / 3)
                              ? p
                              : ((uint64_t)l * 1024ull + p);
        libhbf::HeteroRequest req;
        req.addr = blk_id * 4096ull;
        req.bytes = 4096;
        req.op = libhbf::OpType::READ;
        req.region = libhbf::TensorRegion::EXPERT_WEIGHTS;
        req.arrival_ns = t_layer + (double)p * 10.0;
        expected++;
        mgr.submit(req, [&](const libhbf::HeteroCompletion &) { completed++; });
      }
      for (uint32_t k = 0; k < KV_WRITES_PER_LAYER; ++k) {
        libhbf::HeteroRequest req;
        req.addr = (1000000ull + (uint64_t)l * 128ull + k) * 4096ull;
        req.bytes = 4096;
        req.op = libhbf::OpType::WRITE;
        req.region = libhbf::TensorRegion::KV_CACHE;
        req.arrival_ns = t_layer + 5000.0 + (double)k * 30.0;
        expected++;
        mgr.submit(req, [&](const libhbf::HeteroCompletion &) { completed++; });
      }
    }
    mgr.finish();
    assert(completed == expected);
    return mgr.stats();
  };

  auto s_flat_kv_hbf = run_case(libhbf::AccessParadigm::FLAT_PEER,
                                libhbf::PackagingTopology::BESIDE, true, 0.0, 0.0, 0.0);
  auto s_flat_kv_hbm = run_case(libhbf::AccessParadigm::FLAT_PEER,
                                libhbf::PackagingTopology::BESIDE, false, 0.0, 0.0, 0.0);
  auto s_paging_uvm  = run_case(libhbf::AccessParadigm::VIRTUAL_PAGING,
                                libhbf::PackagingTopology::BESIDE, true, 15000.0, 3000.0, 0.0);
  auto s_paging_hw   = run_case(libhbf::AccessParadigm::VIRTUAL_PAGING,
                                libhbf::PackagingTopology::BESIDE, true, 2000.0, 1000.0, 0.0);
  auto s_prefetch    = run_case(libhbf::AccessParadigm::ASYNC_PREFETCH,
                                libhbf::PackagingTopology::BESIDE, false, 0.0, 0.0, 0.85);
  auto s_cascaded    = run_case(libhbf::AccessParadigm::FLAT_PEER,
                                libhbf::PackagingTopology::CASCADED, false, 0.0, 0.0, 0.0);

  printf("  Flat(KV->HBF)    : meanR=%.2f us, p99R=%.2f us, meanW=%.2f us\n",
         s_flat_kv_hbf.mean_read_lat_ns / 1e3, s_flat_kv_hbf.p99_read_lat_ns / 1e3,
         s_flat_kv_hbf.mean_write_lat_ns / 1e3);
  printf("  Flat(KV->HBM)    : meanR=%.2f us, p99R=%.2f us, meanW=%.2f us\n",
         s_flat_kv_hbm.mean_read_lat_ns / 1e3, s_flat_kv_hbm.p99_read_lat_ns / 1e3,
         s_flat_kv_hbm.mean_write_lat_ns / 1e3);
  printf("  Paging(OS/UVM)   : meanR=%.2f us, meanW=%.2f us, faults=%llu, tlb=%llu, swapout=%llu\n",
         s_paging_uvm.mean_read_lat_ns / 1e3, s_paging_uvm.mean_write_lat_ns / 1e3,
         (unsigned long long)s_paging_uvm.page_faults,
         (unsigned long long)s_paging_uvm.tlb_shootdowns,
         (unsigned long long)s_paging_uvm.dirty_swapouts);
  printf("  Paging(HW-Assist): meanR=%.2f us, meanW=%.2f us, hitRate=%.1f%%, swapout=%llu\n",
         s_paging_hw.mean_read_lat_ns / 1e3, s_paging_hw.mean_write_lat_ns / 1e3,
         s_paging_hw.hbm_hit_rate * 100.0, (unsigned long long)s_paging_hw.dirty_swapouts);
  printf("  AsyncPrefetch    : meanR=%.2f us, p99R=%.2f us, pfHits=%llu, hitRate=%.1f%%\n",
         s_prefetch.mean_read_lat_ns / 1e3, s_prefetch.p99_read_lat_ns / 1e3,
         (unsigned long long)s_prefetch.prefetch_hits, s_prefetch.hbm_hit_rate * 100.0);
  printf("  Cascaded(Flat)   : meanR=%.2f us, p99R=%.2f us, relayWait=%.1f ns\n",
         s_cascaded.mean_read_lat_ns / 1e3, s_cascaded.p99_read_lat_ns / 1e3,
         s_cascaded.total_cascade_wait_ns);

  // Invariants:
  // 1. Flat(KV->HBM) slashes write latency >100x vs Flat(KV->HBF)
  assert(s_flat_kv_hbm.mean_write_lat_ns * 100.0 < s_flat_kv_hbf.mean_write_lat_ns);
  // 2. Virtual paging records real major/minor faults, TLB shootdowns, and dirty swap-outs
  assert(s_paging_uvm.page_faults > 0 && s_paging_uvm.major_page_faults > 0);
  assert(s_paging_uvm.minor_page_faults > 0 && s_paging_uvm.tlb_shootdowns > 0);
  assert(s_paging_uvm.dirty_swapouts > 0);
  // 3. Hardware-assisted paging significantly outperforms OS/UVM fault trap latency
  assert(s_paging_hw.mean_read_lat_ns < s_paging_uvm.mean_read_lat_ns);
  assert(s_paging_hw.mean_write_lat_ns < s_paging_uvm.mean_write_lat_ns);
  assert(s_paging_hw.mean_read_lat_ns < s_flat_kv_hbm.mean_read_lat_ns);
  // 4. Async prefetch avoids page faults and hides HBF latency dramatically
  assert(s_prefetch.prefetch_hits > 0 && s_prefetch.page_faults == 0);
  assert(s_prefetch.mean_read_lat_ns < s_flat_kv_hbm.mean_read_lat_ns * 0.6);
  // 5. Cascaded topology adds relay hop & contention overhead over Beside
  assert(s_cascaded.mean_read_lat_ns > s_flat_kv_hbm.mean_read_lat_ns);
}

static void test_large_page_paging_and_coalescing() {
  // Verify 64 KiB virtual page migration (16 x 4 KiB HBF subpages) + in-flight fault coalescing
  libhbf::HeteroConfig cfg;
  cfg.paradigm = libhbf::AccessParadigm::VIRTUAL_PAGING;
  cfg.topology = libhbf::PackagingTopology::BESIDE;
  cfg.place_experts_in_hbf = true;
  cfg.page_size_bytes = 65536;  // 64 KiB OS page
  cfg.hbm_page_frames = 2;      // small pool to trigger dirty eviction
  cfg.page_fault_service_ns = 10000.0;
  cfg.tlb_shootdown_ns = 2000.0;
  cfg.hbf.num_channels = 16;
  cfg.hbf.speed_grade = 3;
  cfg.hbf.t_r_ns = 15000.0;

  libhbf::HeteroMemMgr mgr(cfg);
  uint64_t done = 0;
  // Two reads to different offsets inside the SAME 64 KiB virtual page while page-in is in flight
  mgr.submit(libhbf::HeteroRequest{1, 0, 4096, libhbf::OpType::READ,
                                   libhbf::TensorRegion::EXPERT_WEIGHTS, 0.0, 0},
             [&](const libhbf::HeteroCompletion &c) { assert(c.page_fault); done++; });
  mgr.submit(libhbf::HeteroRequest{2, 4096, 4096, libhbf::OpType::READ,
                                   libhbf::TensorRegion::EXPERT_WEIGHTS, 500.0, 0},
             [&](const libhbf::HeteroCompletion &c) { assert(c.page_fault); done++; });
  // Third read after page-in completes should be a fast resident HBM hit!
  mgr.submit(libhbf::HeteroRequest{3, 8192, 4096, libhbf::OpType::READ,
                                   libhbf::TensorRegion::EXPERT_WEIGHTS, 80000.0, 0},
             [&](const libhbf::HeteroCompletion &c) { assert(!c.page_fault && c.served_from_hbm); done++; });
  mgr.finish();
  auto st = mgr.stats();
  assert(done == 3);
  assert(st.major_page_faults == 1);  // coalesced into a single 64 KiB fault!
  assert(st.hbf.total_reads == 16);  // 64 KiB = 16 x 4 KiB HBF reads!
  assert(st.hbm_hits == 1);
  printf("  LargePage(64KiB) : faults=%llu, hbfReads=%llu, hbmHits=%llu (coalescing OK)\n",
         (unsigned long long)st.major_page_faults,
         (unsigned long long)st.hbf.total_reads,
         (unsigned long long)st.hbm_hits);
}

int main() {
  test_three_paradigms_on_mixed_decode();
  test_large_page_paging_and_coalescing();
  printf("test_v07_hetero: ALL PASSED\n");
  return 0;
}
