// Unit tests for HBF v0.7.0 HBM-HBF Heterogeneous Memory Manager (HeteroMemMgr)
#include <cassert>
#include <cstdio>
#include <vector>

#include "hbf_hetero.h"

static void test_three_paradigms_on_mixed_decode() {
  // Simulate 4 layers of LLM decode: each layer reads 256 expert pages (1 MiB) +
  // writes 32 KV pages (128 KiB), spaced by 60 us layer compute window.
  const uint32_t LAYERS = 4;
  const uint32_t PAGES_PER_LAYER = 256;
  const uint32_t KV_WRITES_PER_LAYER = 32;
  const double LAYER_COMPUTE_NS = 60000.0;  // 60 us per layer

  auto run_case = [&](libhbf::AccessParadigm paradigm,
                      libhbf::PackagingTopology topo,
                      bool kv_in_hbf,
                      libhbf::WritePolicy wp,
                      double prefetch_acc) -> libhbf::HeteroStats {
    libhbf::HeteroConfig cfg;
    cfg.paradigm = paradigm;
    cfg.topology = topo;
    cfg.place_experts_in_hbf = true;
    cfg.place_kv_in_hbf = kv_in_hbf;
    cfg.cache_block_bytes = 4096;
    cfg.cache_capacity_blocks = 512;  // holds ~2 layers
    cfg.write_policy = wp;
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
      // In ASYNC_PREFETCH, prefetch layer l+1 experts during layer l execution (with hit accuracy)
      if (paradigm == libhbf::AccessParadigm::ASYNC_PREFETCH && l + 1 < LAYERS) {
        uint32_t n_pf = (uint32_t)(PAGES_PER_LAYER * prefetch_acc);
        for (uint32_t p = 0; p < n_pf; ++p) {
          uint64_t addr = ((uint64_t)(l + 1) * 1024ull + p) * 4096ull;
          mgr.issue_prefetch(addr, 4096, t_layer + (double)p * 20.0);
        }
      }
      // Demand expert reads for layer l (with 35% repeated hot experts across layers)
      for (uint32_t p = 0; p < PAGES_PER_LAYER; ++p) {
        uint64_t blk_id = (p < PAGES_PER_LAYER / 3)
                              ? p  // hot shared experts reused every layer!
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
      // KV writes for layer l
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
                                libhbf::PackagingTopology::BESIDE, true,
                                libhbf::WritePolicy::LAZY_WRITEBACK, 0.0);
  auto s_flat_kv_hbm = run_case(libhbf::AccessParadigm::FLAT_PEER,
                                libhbf::PackagingTopology::BESIDE, false,
                                libhbf::WritePolicy::LAZY_WRITEBACK, 0.0);
  auto s_tiered_lazy = run_case(libhbf::AccessParadigm::TIERED_CACHE,
                                libhbf::PackagingTopology::BESIDE, true,
                                libhbf::WritePolicy::LAZY_WRITEBACK, 0.0);
  auto s_prefetch    = run_case(libhbf::AccessParadigm::ASYNC_PREFETCH,
                                libhbf::PackagingTopology::BESIDE, false,
                                libhbf::WritePolicy::LAZY_WRITEBACK, 0.85);
  auto s_cascaded    = run_case(libhbf::AccessParadigm::FLAT_PEER,
                                libhbf::PackagingTopology::CASCADED, false,
                                libhbf::WritePolicy::LAZY_WRITEBACK, 0.0);

  printf("  Flat(KV->HBF)   : meanR=%.2f us, p99R=%.2f us, meanW=%.2f us\n",
         s_flat_kv_hbf.mean_read_lat_ns / 1e3, s_flat_kv_hbf.p99_read_lat_ns / 1e3,
         s_flat_kv_hbf.mean_write_lat_ns / 1e3);
  printf("  Flat(KV->HBM)   : meanR=%.2f us, p99R=%.2f us, meanW=%.2f us\n",
         s_flat_kv_hbm.mean_read_lat_ns / 1e3, s_flat_kv_hbm.p99_read_lat_ns / 1e3,
         s_flat_kv_hbm.mean_write_lat_ns / 1e3);
  printf("  Tiered(LazyWB)  : meanR=%.2f us, p99R=%.2f us, hitRate=%.1f%%, evict=%llu\n",
         s_tiered_lazy.mean_read_lat_ns / 1e3, s_tiered_lazy.p99_read_lat_ns / 1e3,
         s_tiered_lazy.hbm_hit_rate * 100.0, (unsigned long long)s_tiered_lazy.cache_evictions);
  printf("  AsyncPrefetch   : meanR=%.2f us, p99R=%.2f us, pfHits=%llu, hitRate=%.1f%%\n",
         s_prefetch.mean_read_lat_ns / 1e3, s_prefetch.p99_read_lat_ns / 1e3,
         (unsigned long long)s_prefetch.prefetch_hits, s_prefetch.hbm_hit_rate * 100.0);
  printf("  Cascaded(Flat)  : meanR=%.2f us, p99R=%.2f us, relayWait=%.1f ns\n",
         s_cascaded.mean_read_lat_ns / 1e3, s_cascaded.p99_read_lat_ns / 1e3,
         s_cascaded.total_cascade_wait_ns);

  // Sanity invariants:
  // 1. Keeping KV in HBM slashes write latency >100x vs KV in HBF
  assert(s_flat_kv_hbm.mean_write_lat_ns * 100.0 < s_flat_kv_hbf.mean_write_lat_ns);
  // 2. Tiered cache absorbs hot expert reuse + absorbs KV writes into HBM
  assert(s_tiered_lazy.hbm_hit_rate > 0.25);
  assert(s_tiered_lazy.mean_read_lat_ns < s_flat_kv_hbm.mean_read_lat_ns);
  // 3. Async prefetch hides HBF read latency dramatically (>50% lower mean read lat than Flat)
  assert(s_prefetch.prefetch_hits > 0);
  assert(s_prefetch.mean_read_lat_ns < s_flat_kv_hbm.mean_read_lat_ns * 0.6);
  // 4. Cascaded topology adds relay hop & contention overhead over Beside
  assert(s_cascaded.mean_read_lat_ns > s_flat_kv_hbm.mean_read_lat_ns);
}

int main() {
  test_three_paradigms_on_mixed_decode();
  printf("test_v07_hetero: ALL PASSED\n");
  return 0;
}
