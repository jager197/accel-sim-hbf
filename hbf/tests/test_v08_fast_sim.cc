// Unit tests for HBF v0.8.0 Fast LLM Serving & Trace-Replay Frontend
// Verifies:
//   1. Built-in Dense & MoE model catalog + GPU presets
//   2. Data layout policies (expert_striped vs expert_channel_bound channel skew,
//      kv_layer_major vs kv_token_interleaved read amplification, hot_expert_pin)
//   3. Prefetch policies (none vs layer_lookahead vs CPU 25us DMA vs SlipStream
//      paced_staging vs H3 unpaced_stream Base-Die SRAM thrashing)
//   4. External serving request CSV + MoE router trace CSV + raw memory CSV replay

#include <cassert>
#include <cstdio>
#include <fstream>
#include <string>

#include "hbf_llm_serving.h"

using namespace libhbf;

static void test_layouts_and_prefetch_on_moe_serving() {
  ServingSimConfig base;
  bool ok = lookup_builtin_model("qwen3-235b-a22b", &base.model);
  assert(ok);
  ok = lookup_gpu_preset("h200", &base.gpu);
  assert(ok);
  base.num_hbf_stacks = 2;
  base.num_requests = 4;
  base.arrival_rate_rps = 0.0;  // burst at t=0
  base.default_prompt_tokens = 256;
  base.default_output_tokens = 6;
  base.sim_layer_cap = 8;
  base.max_sim_pages_per_layer = 512;

  // 1. Expert Striped vs Expert Channel-Bound layout
  ServingSimConfig c_striped = base;
  c_striped.layout.policy = DataLayoutPolicy::EXPERT_STRIPED;
  auto s_striped = LlmServingEngine(c_striped).run();

  ServingSimConfig c_bound = base;
  c_bound.layout.policy = DataLayoutPolicy::EXPERT_CHANNEL_BOUND;
  auto s_bound = LlmServingEngine(c_bound).run();

  printf("  [Layout] expert_striped : chImb=%.2fx, meanR=%.2f us, tok/s=%.2f\n",
         s_striped.channel_load_imbalance_ratio,
         s_striped.hetero.mean_read_lat_ns / 1e3,
         s_striped.output_throughput_tok_s);
  printf("  [Layout] expert_bound   : chImb=%.2fx, meanR=%.2f us, tok/s=%.2f\n",
         s_bound.channel_load_imbalance_ratio,
         s_bound.hetero.mean_read_lat_ns / 1e3,
         s_bound.output_throughput_tok_s);
  assert(s_bound.channel_load_imbalance_ratio > s_striped.channel_load_imbalance_ratio * 1.15);

  // 2. KV Layer-Major vs KV Token-Interleaved layout (with KV in HBF, TP=4 -> 512 B/tok/layer -> ~8x read amp)
  ServingSimConfig c_kv_major = base;
  c_kv_major.model.tp_degree = 4;
  c_kv_major.hetero.place_kv_in_hbf = true;
  c_kv_major.layout.policy = DataLayoutPolicy::KV_LAYER_MAJOR;
  auto s_kv_major = LlmServingEngine(c_kv_major).run();

  ServingSimConfig c_kv_inter = c_kv_major;
  c_kv_inter.layout.policy = DataLayoutPolicy::KV_TOKEN_INTERLEAVED;
  auto s_kv_inter = LlmServingEngine(c_kv_inter).run();

  printf("  [KVLayout] layer_major  : kvAmp=%.2fx, meanR=%.2f us, tok/s=%.2f\n",
         s_kv_major.kv_read_amplification, s_kv_major.hetero.mean_read_lat_ns / 1e3,
         s_kv_major.output_throughput_tok_s);
  printf("  [KVLayout] token_inter  : kvAmp=%.2fx, meanR=%.2f us, tok/s=%.2f\n",
         s_kv_inter.kv_read_amplification, s_kv_inter.hetero.mean_read_lat_ns / 1e3,
         s_kv_inter.output_throughput_tok_s);
  assert(s_kv_inter.kv_read_amplification > s_kv_major.kv_read_amplification * 5.0);
  assert(s_kv_major.output_throughput_tok_s > s_kv_inter.output_throughput_tok_s * 1.15);

  // 3. Layer Lookahead Prefetch (0 us GPU CopyList vs 25 us CPU DMA vs None)
  ServingSimConfig c_pf_gpu = base;
  c_pf_gpu.hetero.paradigm = AccessParadigm::ASYNC_PREFETCH;
  c_pf_gpu.prefetch = PrefetchStrategy::LAYER_LOOKAHEAD;
  c_pf_gpu.router_pred_accuracy = 0.85;
  c_pf_gpu.hetero.sw_launch_overhead_ns = 0.0;
  auto s_pf_gpu = LlmServingEngine(c_pf_gpu).run();

  ServingSimConfig c_pf_cpu = c_pf_gpu;
  c_pf_cpu.hetero.sw_launch_overhead_ns = 25000.0;  // 25 us CPU round-trip
  auto s_pf_cpu = LlmServingEngine(c_pf_cpu).run();

  printf("  [Prefetch] none         : meanR=%.2f us, TPOT=%.2f ms, tok/s=%.2f\n",
         s_striped.hetero.mean_read_lat_ns / 1e3, s_striped.mean_tpot_ms,
         s_striped.output_throughput_tok_s);
  printf("  [Prefetch] lookahead(0u): meanR=%.2f us, TPOT=%.2f ms, tok/s=%.2f, hit=%.1f%%\n",
         s_pf_gpu.hetero.mean_read_lat_ns / 1e3, s_pf_gpu.mean_tpot_ms,
         s_pf_gpu.output_throughput_tok_s, s_pf_gpu.hetero.hbm_hit_rate * 100.0);
  printf("  [Prefetch] lookahead(CE): meanR=%.2f us, TPOT=%.2f ms, tok/s=%.2f\n",
         s_pf_cpu.hetero.mean_read_lat_ns / 1e3, s_pf_cpu.mean_tpot_ms,
         s_pf_cpu.output_throughput_tok_s);

  assert(s_pf_gpu.hetero.mean_read_lat_ns < s_striped.hetero.mean_read_lat_ns * 0.65);
  assert(s_pf_gpu.output_throughput_tok_s > s_striped.output_throughput_tok_s);

  // 4. SlipStream Paced Staging vs H3 Unpaced Stream on small 16 MB Base-Die SRAM
  ServingSimConfig c_paced = base;
  c_paced.prefetch = PrefetchStrategy::PACED_STAGING;
  c_paced.staging_buffer_mb = 16.0;
  auto s_paced = LlmServingEngine(c_paced).run();

  ServingSimConfig c_unpaced = base;
  c_unpaced.prefetch = PrefetchStrategy::UNPACED_STREAM;
  c_unpaced.staging_buffer_mb = 16.0;
  auto s_unpaced = LlmServingEngine(c_unpaced).run();

  printf("  [Staging16MB] SlipStream: meanR=%.2f us, hit=%.1f%%, evict=%llu\n",
         s_paced.hetero.mean_read_lat_ns / 1e3, s_paced.hetero.hbm_hit_rate * 100.0,
         (unsigned long long)s_paced.hetero.staging_premature_evictions);
  printf("  [Staging16MB] H3 Unpaced: meanR=%.2f us, hit=%.1f%%, evict=%llu\n",
         s_unpaced.hetero.mean_read_lat_ns / 1e3, s_unpaced.hetero.hbm_hit_rate * 100.0,
         (unsigned long long)s_unpaced.hetero.staging_premature_evictions);
  assert(s_paced.hetero.staging_premature_evictions == 0);
  assert(s_paced.hetero.hbm_hit_rate > s_unpaced.hetero.hbm_hit_rate);
  assert(s_paced.hetero.mean_read_lat_ns < s_unpaced.hetero.mean_read_lat_ns);
}

static void test_csv_traces_and_memory_replay() {
  const std::string req_csv = "/tmp/hbf_v08_test_reqs.csv";
  const std::string rtr_csv = "/tmp/hbf_v08_test_router.csv";
  const std::string mem_csv = "/tmp/hbf_v08_test_mem.csv";

  {
    std::ofstream f(req_csv);
    f << "req_id,arrival_ms,prompt_tokens,output_tokens,shared_prefix_tokens,prefix_group_id\n"
      << "1,0.0,1024,4,256,1\n"
      << "2,0.5,1024,4,256,1\n"
      << "3,1.0,1024,4,0,0\n"
      << "4,1.5,1024,4,0,0\n";
  }
  {
    std::ofstream f(rtr_csv);
    f << "step,layer,experts\n"
      << "0,0,0;1;2;3;4;5;6;7\n"
      << "0,1,2;3;4;5;8;9;10;11\n";
  }
  {
    std::ofstream f(mem_csv);
    f << "timestamp_ns,op,addr,bytes,region\n";
    for (int i = 0; i < 256; ++i) {
      f << (i * 50) << ",READ," << (i * 4096) << ",4096,expert\n";
    }
    for (int i = 0; i < 16; ++i) {
      f << (5000 + i * 100) << ",WRITE," << ((10000 + i) * 4096) << ",4096,kv\n";
    }
  }

  ServingSimConfig scfg;
  lookup_builtin_model("qwen3-30b-a3b", &scfg.model);
  lookup_gpu_preset("a100", &scfg.gpu);
  scfg.request_trace_csv = req_csv;
  scfg.router_trace_csv = rtr_csv;
  scfg.prefetch = PrefetchStrategy::PREFIX_KV_PREFETCH;
  scfg.hetero.paradigm = AccessParadigm::ASYNC_PREFETCH;
  scfg.hetero.place_kv_in_hbf = true;
  scfg.sim_layer_cap = 4;
  scfg.chunked_prefill_tokens = 512;
  std::string err;
  auto s = LlmServingEngine(scfg).run(&err);
  assert(err.empty() && s.num_requests == 4 && s.total_output_tokens == 16);

  TraceReplayConfig tcfg;
  tcfg.trace_csv_path = mem_csv;
  tcfg.hetero.paradigm = AccessParadigm::ASYNC_PREFETCH;
  tcfg.hetero.place_kv_in_hbf = false;
  tcfg.trace_prefetch_window = 32;
  tcfg.trace_prefetch_lead_ns = 20000.0;
  TraceReplaySummary ts = {};
  bool ok = run_memory_trace_replay(tcfg, &ts, &err);
  assert(ok && err.empty());
  assert(ts.total_records == 272 && ts.read_records == 256 && ts.write_records == 16);
  assert(ts.hetero.prefetch_issued > 0);
  printf("  [TraceReplay] records=%llu, meanR=%.2f us, meanW=%.2f us, pfIssued=%llu\n",
         (unsigned long long)ts.total_records,
         ts.hetero.mean_read_lat_ns / 1e3,
         ts.hetero.mean_write_lat_ns / 1e3,
         (unsigned long long)ts.hetero.prefetch_issued);

  std::remove(req_csv.c_str());
  std::remove(rtr_csv.c_str());
  std::remove(mem_csv.c_str());
}


static void test_deepseek_v41_flash() {
  ModelSpec m;
  assert(lookup_builtin_model("deepseek-v4.1-flash", &m));
  assert(m.is_moe && m.num_layers == 40 && m.num_experts == 384 && m.top_k_experts == 6);
  assert(m.engram_num_layers == 2 && m.engram_table_gib > 180.0);
  assert(m.total_weight_gib() > 450.0 && m.total_weight_gib() < 520.0);

  ServingSimConfig base;
  base.model = m;
  assert(lookup_gpu_preset("h200", &base.gpu));
  base.hetero.hbm.num_stacks = 4;
  base.hetero.hbm.bw_gbps_per_stack = base.gpu.hbm_bw_gbps_per_stack;
  base.num_hbf_stacks = 2;
  base.hetero.place_dense_in_hbf = false;
  base.hetero.place_experts_in_hbf = true;
  base.hetero.place_engram_in_hbf = true;
  base.hetero.place_kv_in_hbf = false;
  base.num_requests = 4;
  base.arrival_rate_rps = 0.0;
  base.default_prompt_tokens = 1024;
  base.default_output_tokens = 8;
  base.sim_layer_cap = 0;  // exact 40 layers

  // Flat beside 4:2
  ServingSimConfig c_flat = base;
  c_flat.hetero.paradigm = AccessParadigm::FLAT_PEER;
  c_flat.layout.policy = DataLayoutPolicy::EXPERT_STRIPED;
  c_flat.prefetch = PrefetchStrategy::NONE;
  std::string err;
  ServingSummary s_flat = LlmServingEngine(c_flat).run(&err);
  assert(err.empty());
  assert(s_flat.output_throughput_tok_s > 0.0);

  // Async prefetch + 20% hot expert pinning should beat flat
  ServingSimConfig c_pf = base;
  c_pf.hetero.paradigm = AccessParadigm::ASYNC_PREFETCH;
  c_pf.layout.policy = DataLayoutPolicy::EXPERT_STRIPED;
  c_pf.layout.hot_expert_pin_ratio = 0.20;
  c_pf.prefetch = PrefetchStrategy::LAYER_LOOKAHEAD;
  ServingSummary s_pf = LlmServingEngine(c_pf).run(&err);
  assert(err.empty());
  assert(s_pf.output_throughput_tok_s > s_flat.output_throughput_tok_s);

  printf("  [PASS] DeepSeek-V4.1-Flash (%.1f GiB): flat=%.1f tok/s, prefetch+pin=%.1f tok/s\n",
         m.total_weight_gib(), s_flat.output_throughput_tok_s, s_pf.output_throughput_tok_s);
}

int main() {
  test_layouts_and_prefetch_on_moe_serving();
  test_csv_traces_and_memory_replay();
  test_deepseek_v41_flash();
  printf("test_v08_fast_sim: ALL PASSED\n");
  return 0;
}
