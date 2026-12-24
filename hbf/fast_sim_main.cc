// HBF v0.8.0: Standalone Fast Simulator CLI (hbf-fast-sim)
//
// Subcommands:
//   hbf-fast-sim llm-serve [options]     # vLLM-style Dense/MoE serving fast-sim
//   hbf-fast-sim trace-replay [options]  # High-speed memory CSV / extracted .traceg replay
//   hbf-fast-sim --list-models           # Print built-in LLM & GPU presets
//
// Compiles in <3s with any C++17 compiler (zero CUDA / GPGPU-Sim build dependency).

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "hbf_llm_serving.h"

using namespace libhbf;

static void print_usage(const char *prog) {
  printf(
      "HBF-Sim Fast Simulator (v0.8.0) — Event-Driven HBM-HBF & LLM Serving Explorer\n\n"
      "Usage:\n"
      "  %s llm-serve [options]\n"
      "  %s trace-replay --trace <mem_trace.csv> [options]\n"
      "  %s --list-models\n\n"
      "Core [llm-serve] Options:\n"
      "  --model <name>            Built-in model (default: qwen3-235b-a22b)\n"
      "                            Dense: qwen3-1.7b, qwen3-8b, llama3-8b, qwen2.5-32b, llama3-70b, llama3.1-405b\n"
      "                            MoE  : qwen3-30b-a3b, minimax-m2.5-230b, qwen3-235b-a22b,\n"
      "                                   qwen3.5-397b, deepseek-v3-671b, deepseek-v4.1-flash\n"
      "  --gpu <preset>            GPU preset: v100, rtx4090, a100, h100, h200 (default), b200\n"
      "  --tp <N>                  Tensor-parallel degree per node (default: 1)\n"
      "  --weight-bytes <B>        Bytes per weight param: 2.0 (BF16), 1.0 (FP8), 0.5 (INT4)\n"
      "  --paradigm <mode>         flat | paging | async-prefetch | base-die-staging (default: flat)\n"
      "  --topology <topo>         beside (default) | cascaded\n"
      "  --hbm-stacks <N>          Number of HBM stacks (default: from GPU preset)\n"
      "  --hbf-stacks <N>          Number of HBF stacks (default: 2)\n"
      "  --speed-grade <1|2|3>     OCP HBF UCIe speed grade SG1/SG2/SG3 (default: 3)\n"
      "  --tr-us <us>              NAND page sensing latency tR in us (default: 15.0)\n"
      "  --tprog-us <us>           NAND page program latency tPROG in us (default: 200.0)\n"
      "  --dense-in-hbf <0|1>      Place dense weights in HBF (default: 0 for MoE, 1 for Dense)\n"
      "  --experts-in-hbf <0|1>    Place MoE experts in HBF (default: 1)\n"
      "  --kv-in-hbf <0|1>         Place KV cache in HBF (default: 0)\n"
      "  --engram-in-hbf <0|1>     Place Engram N-gram table in HBF (default: 1)\n\n"
      "Data Layout & Prefetch Options:\n"
      "  --layout <policy>         page_stripe (default) | channel_partition | expert_striped |\n"
      "                            expert_channel_bound | kv_layer_major | kv_token_interleaved\n"
      "  --pin-hot-experts <0..1>  Pin top fraction of hot MoE experts in HBM (default: 0.0)\n"
      "  --prefetch <policy>       none (default) | layer_lookahead | paced_staging |\n"
      "                            unpaced_stream | prefix_kv_prefetch\n"
      "  --lookahead <1..3>        Lookahead layers for layer_lookahead (default: 1)\n"
      "  --pred-acc <0..1>         MoE cross-layer router prediction accuracy (default: 0.82)\n"
      "  --sw-launch-us <us>       Prefetch launch overhead: 0 (GPU CopyList) vs 25 (CPU DMA)\n"
      "  --interf-sched <0|1>      Interference-aware HBM scheduling (default: 1)\n"
      "  --staging-mb <MB>         Base-die SRAM staging buffer size in MB (default: 40.0)\n"
      "  --expert-cache-gib <GiB>  HBM page/expert pool capacity in GiB (default: 16.0)\n"
      "  --page-size-kb <KB>       Virtual paging granularity in KiB, e.g. 4 or 64 (default: 4)\n"
      "  --fault-us <us>           Virtual paging fault service latency in us (default: 15.0)\n"
      "  --tlb-us <us>             TLB shootdown latency on page eviction in us (default: 3.0)\n\n"
      "Workload, Trace & Reliability Options:\n"
      "  --request-trace <csv>     Load serving requests CSV (req_id,arrival_ms,prompt,output[,prefix])\n"
      "  --router-trace <csv>      Load MoE router trace CSV (step,layer,e0;e1;...)\n"
      "  --op-profile <csv>        Load sparse-anchor calibrated GPU operator profile CSV\n"
      "  --num-reqs <N>            Synthetic request count when no --request-trace (default: 8)\n"
      "  --arrival-rps <rate>      Poisson arrival rate req/s, 0 = burst at t=0 (default: 8.0)\n"
      "  --prompt-len <toks>       Prompt length per synthetic request (default: 1024)\n"
      "  --output-len <toks>       Output decode tokens per synthetic request (default: 16)\n"
      "  --shared-prefix <toks>    Shared prefix tokens per synthetic request (default: 0)\n"
      "  --max-batch <N>           Continuous batching max concurrent sequences (default: 16)\n"
      "  --chunk-prefill <toks>    Chunked prefill token budget per step (default: 1024)\n"
      "  --sim-layers <K>          Representative layers simulated per step, 0=all (default: 16)\n"
      "  --max-sim-pages <P>       Max 4KiB page events per layer before wave scaling, 0=exact (default: 2048)\n"
      "  --suspend <0|1>           Enable bounded NAND Program Suspend (default: 1)\n"
      "  --ecc <0|1>               Enable 3D TLC RBER + Progressive LDPC model (default: 0)\n"
      "  --pec <cycles>            NAND P/E cycle wear count when --ecc 1 (default: 0)\n"
      "  --thermal <0|1>           Enable RC thermal + OCP Table 34 4-state throttling (default: 0)\n\n"
      "Output Options:\n"
      "  --tag <label>             Experiment tag recorded in CSV/JSON output (default: run)\n"
      "  --json-out <file.json>    Write full structured JSON summary\n"
      "  --csv-out <file.csv>      Append one summary row to CSV (creates header automatically)\n"
      "  --req-csv-out <file.csv>  Write per-request TTFT/TPOT breakdown CSV\n\n"
      "Core [trace-replay] Additional Options:\n"
      "  --trace <file.csv>        Input memory trace CSV (generic or hbf_trace cycle CSV)\n"
      "  --clock-mhz <MHz>         Cycle-to-ns clock for sim_cycle CSVs (default: 1000.0)\n"
      "  --trace-pf-window <N>     Prefetch N upcoming unique 4KiB read pages (default: 0)\n"
      "  --trace-pf-lead-us <us>   Lookahead lead time in us for trace prefetch (default: 15.0)\n"
      "  --max-reqs <N>            Cap replayed trace lines, 0 = all (default: 0)\n",
      prog, prog, prog);
}

static void print_catalog() {
  const char *models[] = {
      "qwen3-1.7b",       "qwen3-8b",         "llama3-8b",        "qwen2.5-32b",
      "llama3-70b",       "llama3.1-405b",    "qwen3-30b-a3b",    "minimax-m2.5-230b",
      "qwen3-235b-a22b",  "qwen3.5-397b",     "deepseek-v3-671b", "deepseek-v4.1-flash"};
  printf("Built-in LLM Models:\n");
  printf("  %-20s %-6s %-6s %-10s %-12s %-10s\n",
         "Name", "Type", "Layers", "Weights", "SingleExp", "KV/tok/lyr");
  for (const char *nm : models) {
    ModelSpec m;
    lookup_builtin_model(nm, &m);
    printf("  %-20s %-6s %-6u %7.1f GiB %8.2f MiB %7u B\n",
           m.name.c_str(), m.is_moe ? "MoE" : "Dense", m.num_layers,
           m.total_weight_gib(),
           (double)m.single_expert_bytes() / (1024.0 * 1024.0),
           m.kv_bytes_per_token_per_layer());
  }
  const char *gpus[] = {"v100", "rtx4090", "a100", "h100", "h200", "b200"};
  printf("\nBuilt-in GPU Presets:\n");
  printf("  %-10s %10s %10s %10s %12s\n", "GPU", "BF16 TFLOP", "FP8 TFLOP", "HBM Stacks", "HBM BW/stack");
  for (const char *g : gpus) {
    GpuPreset p;
    lookup_gpu_preset(g, &p);
    printf("  %-10s %10.0f %10.0f %10u %9.0f GB/s\n",
           p.name.c_str(), p.bf16_tflops, p.fp8_tflops,
           p.default_hbm_stacks, p.hbm_bw_gbps_per_stack);
  }
}

static bool parse_paradigm_str(const std::string &s, AccessParadigm *out) {
  std::string k = to_lower_str(s);
  if (k == "flat" || k == "flat_peer" || k == "direct") {
    *out = AccessParadigm::FLAT_PEER; return true;
  }
  if (k == "paging" || k == "virtual_paging" || k == "vm") {
    *out = AccessParadigm::VIRTUAL_PAGING; return true;
  }
  if (k == "async-prefetch" || k == "async_prefetch" || k == "prefetch") {
    *out = AccessParadigm::ASYNC_PREFETCH; return true;
  }
  if (k == "base-die-staging" || k == "base_die_staging" || k == "staging") {
    *out = AccessParadigm::BASE_DIE_STAGING; return true;
  }
  return false;
}

static void write_serving_json(const std::string &path,
                               const std::string &tag,
                               const ServingSummary &s,
                               double wall_ms) {
  std::ofstream f(path);
  f << std::fixed << std::setprecision(4);
  f << "{\n"
    << "  \"tag\": \"" << tag << "\",\n"
    << "  \"model\": \"" << s.model_name << "\",\n"
    << "  \"gpu\": \"" << s.gpu_name << "\",\n"
    << "  \"paradigm\": \"" << s.paradigm_name << "\",\n"
    << "  \"topology\": \"" << s.topology_name << "\",\n"
    << "  \"layout\": \"" << s.layout_name << "\",\n"
    << "  \"prefetch\": \"" << s.prefetch_name << "\",\n"
    << "  \"num_requests\": " << s.num_requests << ",\n"
    << "  \"total_prompt_tokens\": " << s.total_prompt_tokens << ",\n"
    << "  \"total_output_tokens\": " << s.total_output_tokens << ",\n"
    << "  \"total_time_ms\": " << s.total_time_ms << ",\n"
    << "  \"output_throughput_tok_s\": " << s.output_throughput_tok_s << ",\n"
    << "  \"total_throughput_tok_s\": " << s.total_throughput_tok_s << ",\n"
    << "  \"mean_ttft_ms\": " << s.mean_ttft_ms << ",\n"
    << "  \"p50_ttft_ms\": " << s.p50_ttft_ms << ",\n"
    << "  \"p99_ttft_ms\": " << s.p99_ttft_ms << ",\n"
    << "  \"mean_tpot_ms\": " << s.mean_tpot_ms << ",\n"
    << "  \"p50_tpot_ms\": " << s.p50_tpot_ms << ",\n"
    << "  \"p99_tpot_ms\": " << s.p99_tpot_ms << ",\n"
    << "  \"total_compute_ms\": " << s.total_compute_ms << ",\n"
    << "  \"total_exposed_mem_stall_ms\": " << s.total_exposed_mem_stall_ms << ",\n"
    << "  \"mean_read_lat_us\": " << s.hetero.mean_read_lat_ns / 1e3 << ",\n"
    << "  \"p99_read_lat_us\": " << s.hetero.p99_read_lat_ns / 1e3 << ",\n"
    << "  \"mean_write_lat_us\": " << s.hetero.mean_write_lat_ns / 1e3 << ",\n"
    << "  \"hbm_hit_pct\": " << s.hetero.hbm_hit_rate * 100.0 << ",\n"
    << "  \"prefetch_issued\": " << s.hetero.prefetch_issued << ",\n"
    << "  \"prefetch_hits\": " << (s.hetero.prefetch_hits + s.hetero.prefetch_inflight_hits) << ",\n"
    << "  \"page_faults\": " << s.hetero.page_faults << ",\n"
    << "  \"tlb_shootdowns\": " << s.hetero.tlb_shootdowns << ",\n"
    << "  \"dirty_swapouts\": " << s.hetero.dirty_swapouts << ",\n"
    << "  \"staging_premature_evictions\": " << s.hetero.staging_premature_evictions << ",\n"
    << "  \"staging_refetches\": " << s.hetero.staging_refetches << ",\n"
    << "  \"channel_load_imbalance_ratio\": " << s.channel_load_imbalance_ratio << ",\n"
    << "  \"kv_read_amplification\": " << s.kv_read_amplification << ",\n"
    << "  \"hbm_rw_turnarounds\": " << s.hetero.hbm_rw_turnarounds << ",\n"
    << "  \"energy_j_per_output_token\": " << s.energy_j_per_output_token << ",\n"
    << "  \"peak_temp_c\": " << s.hetero.hbf.peak_temp_c << ",\n"
    << "  \"sim_wall_ms\": " << wall_ms << "\n"
    << "}\n";
}

static void append_serving_csv(const std::string &path,
                               const std::string &tag,
                               const ServingSummary &s,
                               double wall_ms) {
  bool need_hdr = true;
  {
    std::ifstream chk(path);
    if (chk.good() && chk.peek() != std::ifstream::traits_type::eof()) need_hdr = false;
  }
  std::ofstream f(path, std::ios::app);
  if (need_hdr) {
    f << "tag,model,gpu,paradigm,topology,layout,prefetch,num_reqs,prompt_toks,output_toks,"
      << "total_time_ms,output_tok_s,mean_ttft_ms,p99_ttft_ms,mean_tpot_ms,p99_tpot_ms,"
      << "compute_ms,exposed_mem_ms,mean_read_us,p99_read_us,mean_write_us,hbm_hit_pct,"
      << "prefetch_hits,page_faults,tlb_shootdowns,dirty_swapouts,staging_evict,staging_refetch,"
      << "ch_imbalance,kv_read_amp,hbm_turnarounds,j_per_tok,peak_temp_c,sim_wall_ms\n";
  }
  f << std::fixed << std::setprecision(3)
    << tag << "," << s.model_name << "," << s.gpu_name << ","
    << s.paradigm_name << "," << s.topology_name << ","
    << s.layout_name << "," << s.prefetch_name << ","
    << s.num_requests << "," << s.total_prompt_tokens << "," << s.total_output_tokens << ","
    << s.total_time_ms << "," << s.output_throughput_tok_s << ","
    << s.mean_ttft_ms << "," << s.p99_ttft_ms << ","
    << s.mean_tpot_ms << "," << s.p99_tpot_ms << ","
    << s.total_compute_ms << "," << s.total_exposed_mem_stall_ms << ","
    << s.hetero.mean_read_lat_ns / 1e3 << "," << s.hetero.p99_read_lat_ns / 1e3 << ","
    << s.hetero.mean_write_lat_ns / 1e3 << "," << s.hetero.hbm_hit_rate * 100.0 << ","
    << (s.hetero.prefetch_hits + s.hetero.prefetch_inflight_hits) << ","
    << s.hetero.page_faults << "," << s.hetero.tlb_shootdowns << "," << s.hetero.dirty_swapouts << ","
    << s.hetero.staging_premature_evictions << "," << s.hetero.staging_refetches << ","
    << s.channel_load_imbalance_ratio << "," << s.kv_read_amplification << ","
    << s.hetero.hbm_rw_turnarounds << "," << s.energy_j_per_output_token << ","
    << s.hetero.hbf.peak_temp_c << "," << wall_ms << "\n";
}

int main(int argc, char **argv) {
  if (argc < 2) {
    print_usage(argv[0]);
    return 1;
  }
  std::string cmd = argv[1];
  if (cmd == "-h" || cmd == "--help" || cmd == "help") {
    print_usage(argv[0]);
    return 0;
  }
  if (cmd == "--list-models" || cmd == "list-models") {
    print_catalog();
    return 0;
  }
  if (cmd != "llm-serve" && cmd != "trace-replay") {
    fprintf(stderr, "Unknown subcommand '%s'. Expected 'llm-serve' or 'trace-replay'.\n", cmd.c_str());
    return 2;
  }

  ServingSimConfig scfg;
  lookup_builtin_model("qwen3-235b-a22b", &scfg.model);
  lookup_gpu_preset("h200", &scfg.gpu);

  // Sync default HBM & HBF settings cleanly
  scfg.hetero.hbm.num_stacks = scfg.gpu.default_hbm_stacks;
  scfg.hetero.hbm.bw_gbps_per_stack = scfg.gpu.hbm_bw_gbps_per_stack;
  scfg.hetero.hbf.speed_grade = 3;
  scfg.hetero.hbf.t_r_ns = 15000.0;
  scfg.hetero.hbf.t_prog_ns = 200000.0;
  scfg.hetero.hbf.prog_suspend_enabled = true;
  scfg.hetero.hbf.min_prog_slice_ns = 10000.0;
  scfg.hetero.hbf.ecc.enabled = false;
  scfg.hetero.hbf.thermal.enabled = false;

  TraceReplayConfig tcfg;
  tcfg.hetero = scfg.hetero;

  bool user_set_dense_in_hbf = false;
  bool user_set_kv_in_hbf = false;
  bool user_set_hbm_stacks = false;
  uint32_t hbm_stacks_override = 4;
  double weight_bytes_override = -1.0;
  uint32_t tp_override = 0;
  std::string tag = "run";
  std::string json_out, csv_out, req_csv_out;

  auto need_arg = [&](int i) {
    if (i + 1 >= argc) {
      fprintf(stderr, "Missing value for option '%s'\n", argv[i]);
      std::exit(2);
    }
    return std::string(argv[i + 1]);
  };

  for (int i = 2; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "-h" || a == "--help") {
      print_usage(argv[0]);
      return 0;
    } else if (a == "--model") {
      std::string v = need_arg(i++);
      if (!lookup_builtin_model(v, &scfg.model)) {
        fprintf(stderr, "Unknown model '%s'. Run --list-models to see built-ins.\n", v.c_str());
        return 2;
      }
    } else if (a == "--gpu") {
      std::string v = need_arg(i++);
      if (!lookup_gpu_preset(v, &scfg.gpu)) {
        fprintf(stderr, "Unknown GPU preset '%s'.\n", v.c_str());
        return 2;
      }
    } else if (a == "--tp") {
      tp_override = (uint32_t)std::stoul(need_arg(i++));
    } else if (a == "--weight-bytes") {
      weight_bytes_override = std::stod(need_arg(i++));
    } else if (a == "--paradigm") {
      std::string v = need_arg(i++);
      if (!parse_paradigm_str(v, &scfg.hetero.paradigm)) {
        fprintf(stderr, "Invalid --paradigm '%s'.\n", v.c_str());
        return 2;
      }
    } else if (a == "--topology") {
      std::string v = to_lower_str(need_arg(i++));
      if (v == "beside") scfg.hetero.topology = PackagingTopology::BESIDE;
      else if (v == "cascaded" || v == "cascade") scfg.hetero.topology = PackagingTopology::CASCADED;
      else { fprintf(stderr, "Invalid --topology '%s'.\n", v.c_str()); return 2; }
    } else if (a == "--hbm-stacks") {
      user_set_hbm_stacks = true;
      hbm_stacks_override = (uint32_t)std::stoul(need_arg(i++));
    } else if (a == "--hbf-stacks") {
      scfg.num_hbf_stacks = (uint32_t)std::stoul(need_arg(i++));
    } else if (a == "--speed-grade") {
      scfg.hetero.hbf.speed_grade = (uint32_t)std::stoul(need_arg(i++));
    } else if (a == "--tr-us") {
      scfg.hetero.hbf.t_r_ns = std::stod(need_arg(i++)) * 1e3;
    } else if (a == "--tprog-us") {
      scfg.hetero.hbf.t_prog_ns = std::stod(need_arg(i++)) * 1e3;
    } else if (a == "--dense-in-hbf") {
      user_set_dense_in_hbf = true;
      scfg.hetero.place_dense_in_hbf = (std::stoi(need_arg(i++)) != 0);
    } else if (a == "--experts-in-hbf") {
      scfg.hetero.place_experts_in_hbf = (std::stoi(need_arg(i++)) != 0);
    } else if (a == "--kv-in-hbf") {
      user_set_kv_in_hbf = true;
      scfg.hetero.place_kv_in_hbf = (std::stoi(need_arg(i++)) != 0);
    } else if (a == "--engram-in-hbf") {
      scfg.hetero.place_engram_in_hbf = (std::stoi(need_arg(i++)) != 0);
    } else if (a == "--layout") {
      std::string v = need_arg(i++);
      if (!parse_layout_policy(v, &scfg.layout.policy)) {
        fprintf(stderr, "Invalid --layout '%s'.\n", v.c_str());
        return 2;
      }
    } else if (a == "--pin-hot-experts") {
      scfg.layout.hot_expert_pin_ratio = std::stod(need_arg(i++));
    } else if (a == "--prefetch") {
      std::string v = need_arg(i++);
      if (!parse_prefetch_strategy(v, &scfg.prefetch)) {
        fprintf(stderr, "Invalid --prefetch '%s'.\n", v.c_str());
        return 2;
      }
    } else if (a == "--lookahead") {
      scfg.lookahead_layers = (uint32_t)std::stoul(need_arg(i++));
    } else if (a == "--pred-acc") {
      scfg.router_pred_accuracy = std::stod(need_arg(i++));
    } else if (a == "--sw-launch-us") {
      scfg.hetero.sw_launch_overhead_ns = std::stod(need_arg(i++)) * 1e3;
    } else if (a == "--interf-sched") {
      scfg.hetero.interference_aware_hbm_sched = (std::stoi(need_arg(i++)) != 0);
    } else if (a == "--staging-mb") {
      scfg.staging_buffer_mb = std::stod(need_arg(i++));
    } else if (a == "--expert-cache-gib") {
      scfg.hbm_expert_cache_gib = std::stod(need_arg(i++));
    } else if (a == "--page-size-kb") {
      scfg.hetero.page_size_bytes = (uint32_t)std::stoul(need_arg(i++)) * 1024u;
    } else if (a == "--fault-us") {
      scfg.hetero.page_fault_service_ns = std::stod(need_arg(i++)) * 1e3;
    } else if (a == "--tlb-us") {
      scfg.hetero.tlb_shootdown_ns = std::stod(need_arg(i++)) * 1e3;
    } else if (a == "--request-trace") {
      scfg.request_trace_csv = need_arg(i++);
    } else if (a == "--router-trace") {
      scfg.router_trace_csv = need_arg(i++);
    } else if (a == "--op-profile") {
      scfg.op_profile_csv = need_arg(i++);
    } else if (a == "--num-reqs") {
      scfg.num_requests = (uint32_t)std::stoul(need_arg(i++));
    } else if (a == "--arrival-rps") {
      scfg.arrival_rate_rps = std::stod(need_arg(i++));
    } else if (a == "--prompt-len") {
      scfg.default_prompt_tokens = (uint32_t)std::stoul(need_arg(i++));
    } else if (a == "--output-len") {
      scfg.default_output_tokens = (uint32_t)std::stoul(need_arg(i++));
    } else if (a == "--shared-prefix") {
      scfg.default_shared_prefix_tokens = (uint32_t)std::stoul(need_arg(i++));
    } else if (a == "--max-batch") {
      scfg.max_batch_size = (uint32_t)std::stoul(need_arg(i++));
    } else if (a == "--chunk-prefill") {
      scfg.chunked_prefill_tokens = (uint32_t)std::stoul(need_arg(i++));
    } else if (a == "--sim-layers") {
      scfg.sim_layer_cap = (uint32_t)std::stoul(need_arg(i++));
    } else if (a == "--max-sim-pages") {
      scfg.max_sim_pages_per_layer = (uint32_t)std::stoul(need_arg(i++));
    } else if (a == "--compute-scale") {
      scfg.compute_calibration_scale = std::stod(need_arg(i++));
    } else if (a == "--zipf-alpha") {
      scfg.expert_zipf_alpha = std::stod(need_arg(i++));
    } else if (a == "--suspend") {
      scfg.hetero.hbf.prog_suspend_enabled = (std::stoi(need_arg(i++)) != 0);
    } else if (a == "--ecc") {
      scfg.hetero.hbf.ecc.enabled = (std::stoi(need_arg(i++)) != 0);
    } else if (a == "--pec") {
      scfg.hetero.hbf.ecc.initial_pec = (unsigned)std::stoul(need_arg(i++));
    } else if (a == "--thermal") {
      scfg.hetero.hbf.thermal.enabled = (std::stoi(need_arg(i++)) != 0);
    } else if (a == "--seed") {
      scfg.rng_seed = (uint32_t)std::stoul(need_arg(i++));
    } else if (a == "--tag") {
      tag = need_arg(i++);
    } else if (a == "--json-out") {
      json_out = need_arg(i++);
    } else if (a == "--csv-out") {
      csv_out = need_arg(i++);
    } else if (a == "--req-csv-out") {
      req_csv_out = need_arg(i++);
    } else if (a == "--trace") {
      tcfg.trace_csv_path = need_arg(i++);
    } else if (a == "--clock-mhz") {
      tcfg.clock_mhz = std::stod(need_arg(i++));
    } else if (a == "--trace-pf-window") {
      tcfg.trace_prefetch_window = (uint32_t)std::stoul(need_arg(i++));
    } else if (a == "--trace-pf-lead-us") {
      tcfg.trace_prefetch_lead_ns = std::stod(need_arg(i++)) * 1e3;
    } else if (a == "--max-reqs") {
      tcfg.max_requests = std::stoull(need_arg(i++));
    } else {
      fprintf(stderr, "Unknown option '%s'. Run with --help.\n", a.c_str());
      return 2;
    }
  }

  // Finalize model & GPU overrides
  if (tp_override > 0) scfg.model.tp_degree = tp_override;
  if (weight_bytes_override > 0.0) {
    scfg.model.weight_bytes_per_elem = weight_bytes_override;
    scfg.model.expert_weight_bytes_per_elem = 0.0;
  }
  scfg.hetero.hbm.num_stacks = user_set_hbm_stacks ? hbm_stacks_override : scfg.gpu.default_hbm_stacks;
  scfg.hetero.hbm.bw_gbps_per_stack = scfg.gpu.hbm_bw_gbps_per_stack;
  // For Dense models, weights ARE dense weights -> default to placing them in HBF unless overridden
  if (!user_set_dense_in_hbf) {
    scfg.hetero.place_dense_in_hbf = !scfg.model.is_moe;
  }

  if (cmd == "llm-serve") {
    auto t0 = std::chrono::steady_clock::now();
    LlmServingEngine eng(scfg);
    std::string err;
    ServingSummary s = eng.run(&err);
    auto t1 = std::chrono::steady_clock::now();
    double wall_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    if (!err.empty()) {
      fprintf(stderr, "Error: %s\n", err.c_str());
      return 1;
    }

    printf("================= HBF-Sim Fast LLM Serving Summary =================\n");
    printf("Tag / Model / GPU   : %s | %s (%.1f GiB, TP=%u) | %s (%u HBM : %u HBF %s)\n",
           tag.c_str(), s.model_name.c_str(), scfg.model.total_weight_gib(),
           scfg.model.tp_degree, s.gpu_name.c_str(),
           scfg.hetero.hbm.num_stacks, scfg.num_hbf_stacks, s.topology_name.c_str());
    printf("Paradigm / Prefetch : %s | layout=%s | prefetch=%s\n",
           s.paradigm_name.c_str(), s.layout_name.c_str(), s.prefetch_name.c_str());
    printf("Workload            : %u reqs | prompt=%llu toks | output=%llu toks | steps=%u\n",
           s.num_requests,
           (unsigned long long)s.total_prompt_tokens,
           (unsigned long long)s.total_output_tokens,
           s.scheduler_steps);
    printf("End-to-End Serving  : Total=%.2f ms | Output=%.2f tok/s | Total=%.2f tok/s\n",
           s.total_time_ms, s.output_throughput_tok_s, s.total_throughput_tok_s);
    printf("TTFT / TPOT         : TTFT mean=%.2f ms (p99=%.2f ms) | TPOT mean=%.2f ms (p99=%.2f ms)\n",
           s.mean_ttft_ms, s.p99_ttft_ms, s.mean_tpot_ms, s.p99_tpot_ms);
    printf("Compute vs Stall    : GPU Compute=%.2f ms | Exposed Mem Stall=%.2f ms\n",
           s.total_compute_ms, s.total_exposed_mem_stall_ms);
    printf("Memory & Layout     : meanR=%.2f us (p99=%.2f us) | meanW=%.2f us | HBM Hit=%.1f%%\n",
           s.hetero.mean_read_lat_ns / 1e3, s.hetero.p99_read_lat_ns / 1e3,
           s.hetero.mean_write_lat_ns / 1e3, s.hetero.hbm_hit_rate * 100.0);
    printf("Paging / Prefetch   : pfHits=%llu (pfPages=%llu) | faults=%llu (TLB=%llu, swapOut=%llu) | stageEvict=%llu\n",
           (unsigned long long)(s.hetero.prefetch_hits + s.hetero.prefetch_inflight_hits),
           (unsigned long long)s.hetero.prefetch_issued,
           (unsigned long long)s.hetero.page_faults,
           (unsigned long long)s.hetero.tlb_shootdowns,
           (unsigned long long)s.hetero.dirty_swapouts,
           (unsigned long long)s.hetero.staging_premature_evictions);
    printf("Channel & KV Metrics: ChImbalance=%.2fx | KVReadAmp=%.2fx | HBMTurn=%llu | %.2f J/tok\n",
           s.channel_load_imbalance_ratio, s.kv_read_amplification,
           (unsigned long long)s.hetero.hbm_rw_turnarounds, s.energy_j_per_output_token);
    printf("Simulation Wall Time: %.2f ms\n", wall_ms);
    printf("====================================================================\n");

    if (!json_out.empty()) write_serving_json(json_out, tag, s, wall_ms);
    if (!csv_out.empty()) append_serving_csv(csv_out, tag, s, wall_ms);
    if (!req_csv_out.empty()) {
      std::ofstream rf(req_csv_out);
      rf << "req_id,arrival_ms,first_token_ms,finish_ms,ttft_ms,mean_tpot_ms,prompt_tokens,output_tokens\n";
      rf << std::fixed << std::setprecision(3);
      for (const auto &r : s.per_request) {
        rf << r.req_id << "," << r.arrival_ms << "," << r.first_token_ms << ","
           << r.finish_ms << "," << r.ttft_ms << "," << r.mean_tpot_ms << ","
           << r.prompt_tokens << "," << r.output_tokens << "\n";
      }
    }
    return 0;
  }

  // Subcommand: trace-replay
  if (tcfg.trace_csv_path.empty()) {
    fprintf(stderr, "Error: trace-replay requires --trace <mem_trace.csv>\n");
    return 2;
  }
  tcfg.hetero = scfg.hetero;
  if (!user_set_dense_in_hbf) tcfg.hetero.place_dense_in_hbf = true;
  if (!user_set_kv_in_hbf) tcfg.hetero.place_kv_in_hbf = true;
  tcfg.layout = scfg.layout;
  tcfg.num_hbf_stacks = scfg.num_hbf_stacks;
  if (scfg.prefetch == PrefetchStrategy::PACED_STAGING) {
    tcfg.hetero.paradigm = AccessParadigm::BASE_DIE_STAGING;
    tcfg.hetero.staging_demand_paced = true;
    if (tcfg.trace_prefetch_window == 0) tcfg.trace_prefetch_window = 64;
  } else if (scfg.prefetch == PrefetchStrategy::UNPACED_STREAM) {
    tcfg.hetero.paradigm = AccessParadigm::BASE_DIE_STAGING;
    tcfg.hetero.staging_demand_paced = false;
    if (tcfg.trace_prefetch_window == 0) tcfg.trace_prefetch_window = 512;
  } else if (scfg.prefetch == PrefetchStrategy::LAYER_LOOKAHEAD) {
    if (tcfg.hetero.paradigm == AccessParadigm::FLAT_PEER)
      tcfg.hetero.paradigm = AccessParadigm::ASYNC_PREFETCH;
    if (tcfg.trace_prefetch_window == 0) tcfg.trace_prefetch_window = 64;
  }
  uint32_t pg_b = std::max(4096u, tcfg.hetero.hbf.page_bytes);
  tcfg.hetero.staging_buffer_frames =
      std::max<uint64_t>(16ull, (uint64_t)((scfg.staging_buffer_mb * 1024.0 * 1024.0) / pg_b));
  tcfg.hetero.hbm_page_frames =
      std::max<uint64_t>(64ull, (uint64_t)((scfg.hbm_expert_cache_gib * 1024.0 * 1024.0 * 1024.0) /
                                           tcfg.hetero.effective_page_bytes()));
  tcfg.hetero.prefetch_buffer_blocks = tcfg.hetero.hbm_page_frames;

  auto t0 = std::chrono::steady_clock::now();
  TraceReplaySummary ts = {};
  std::string err;
  if (!run_memory_trace_replay(tcfg, &ts, &err)) {
    fprintf(stderr, "Error: %s\n", err.c_str());
    return 1;
  }
  auto t1 = std::chrono::steady_clock::now();
  ts.wall_clock_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
  ts.sim_rate_kreqs_s = (double)ts.total_records / std::max(0.001, ts.wall_clock_ms);

  printf("================ HBF-Sim Fast Trace Replay Summary =================\n");
  printf("Tag / Trace         : %s | %s\n", tag.c_str(), tcfg.trace_csv_path.c_str());
  printf("Records             : %llu total (%llu reads, %llu writes)\n",
         (unsigned long long)ts.total_records,
         (unsigned long long)ts.read_records,
         (unsigned long long)ts.write_records);
  printf("Layout / Topology   : %s | %s (%u HBF stacks)\n",
         layout_policy_name(tcfg.layout.policy),
         tcfg.hetero.topology == PackagingTopology::CASCADED ? "cascaded" : "beside",
         tcfg.num_hbf_stacks);
  printf("Latency & BW        : meanR=%.2f us (p99=%.2f us) | meanW=%.2f us | effBW=%.2f GB/s\n",
         ts.hetero.mean_read_lat_ns / 1e3, ts.hetero.p99_read_lat_ns / 1e3,
         ts.hetero.mean_write_lat_ns / 1e3, ts.hetero.eff_demand_bw_gbps);
  printf("Hits & Channel Skew : HBM Hit=%.1f%% | pfHits=%llu | faults=%llu | ChImbalance=%.2fx\n",
         ts.hetero.hbm_hit_rate * 100.0,
         (unsigned long long)(ts.hetero.prefetch_hits + ts.hetero.prefetch_inflight_hits),
         (unsigned long long)ts.hetero.page_faults,
         ts.channel_load_imbalance_ratio);
  printf("Replay Wall Time    : %.2f ms (%.1f K reqs/s)\n", ts.wall_clock_ms, ts.sim_rate_kreqs_s);
  printf("====================================================================\n");

  if (!csv_out.empty()) {
    bool need_hdr = true;
    {
      std::ifstream chk(csv_out);
      if (chk.good() && chk.peek() != std::ifstream::traits_type::eof()) need_hdr = false;
    }
    std::ofstream f(csv_out, std::ios::app);
    if (need_hdr) {
      f << "tag,trace,records,reads,writes,layout,mean_read_us,p99_read_us,mean_write_us,"
        << "eff_bw_gbps,hbm_hit_pct,prefetch_hits,page_faults,ch_imbalance,wall_ms,kreqs_s\n";
    }
    f << std::fixed << std::setprecision(3)
      << tag << "," << tcfg.trace_csv_path << "," << ts.total_records << ","
      << ts.read_records << "," << ts.write_records << ","
      << layout_policy_name(tcfg.layout.policy) << ","
      << ts.hetero.mean_read_lat_ns / 1e3 << "," << ts.hetero.p99_read_lat_ns / 1e3 << ","
      << ts.hetero.mean_write_lat_ns / 1e3 << "," << ts.hetero.eff_demand_bw_gbps << ","
      << ts.hetero.hbm_hit_rate * 100.0 << ","
      << (ts.hetero.prefetch_hits + ts.hetero.prefetch_inflight_hits) << ","
      << ts.hetero.page_faults << "," << ts.channel_load_imbalance_ratio << ","
      << ts.wall_clock_ms << "," << ts.sim_rate_kreqs_s << "\n";
  }
  if (!json_out.empty()) {
    std::ofstream jf(json_out);
    jf << std::fixed << std::setprecision(4)
       << "{\n"
       << "  \"tag\": \"" << tag << "\",\n"
       << "  \"trace\": \"" << tcfg.trace_csv_path << "\",\n"
       << "  \"total_records\": " << ts.total_records << ",\n"
       << "  \"read_records\": " << ts.read_records << ",\n"
       << "  \"write_records\": " << ts.write_records << ",\n"
       << "  \"mean_read_lat_us\": " << ts.hetero.mean_read_lat_ns / 1e3 << ",\n"
       << "  \"p99_read_lat_us\": " << ts.hetero.p99_read_lat_ns / 1e3 << ",\n"
       << "  \"mean_write_lat_us\": " << ts.hetero.mean_write_lat_ns / 1e3 << ",\n"
       << "  \"eff_demand_bw_gbps\": " << ts.hetero.eff_demand_bw_gbps << ",\n"
       << "  \"hbm_hit_pct\": " << ts.hetero.hbm_hit_rate * 100.0 << ",\n"
       << "  \"channel_load_imbalance_ratio\": " << ts.channel_load_imbalance_ratio << ",\n"
       << "  \"wall_clock_ms\": " << ts.wall_clock_ms << ",\n"
       << "  \"sim_rate_kreqs_s\": " << ts.sim_rate_kreqs_s << "\n"
       << "}\n";
  }
  return 0;
}
