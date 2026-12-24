// HBF v0.8.0: vLLM-Style LLM Serving Fast-Sim & Trace-Replay Frontend
//             (hbf_llm_serving.h)
//
// Connects realistic Dense & MoE LLM inference scheduling (Continuous Batching,
// Chunked Prefill, Paged KV Cache, multi-turn prefix reuse, calibrated Roofline
// GPU operator timing) and raw memory trace replay directly to HeteroMemMgr +
// libhbf::HbfDevice.
//
// Zero external dependencies beyond C++17 standard library + hbf/*.h.

#ifndef HBF_LLM_SERVING_H
#define HBF_LLM_SERVING_H

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <numeric>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "hbf_hetero.h"
#include "hbf_layout.h"

namespace libhbf {

// ============================================================================
// 1. Model Catalog (10 Built-in Dense & MoE LLMs + Custom Spec)
// ============================================================================
struct ModelSpec {
  std::string name = "qwen3-235b-a22b";
  bool is_moe = true;
  uint32_t num_layers = 94;
  uint32_t hidden_dim = 4096;
  uint32_t dense_ffn_dim = 0;       // Used when !is_moe (or shared dense FFN)
  uint32_t num_experts = 128;       // Total routed experts per MoE layer
  uint32_t top_k_experts = 8;       // Active routed experts per token
  uint32_t shared_experts = 0;      // Always-active shared experts per MoE layer
  uint32_t expert_ffn_dim = 1536;   // Intermediate dim per MoE expert
  uint32_t num_q_heads = 64;
  uint32_t num_kv_heads = 4;
  uint32_t head_dim = 128;
  double weight_bytes_per_elem = 2.0;  // 2.0 = BF16/FP16, 1.0 = FP8, 0.5 = INT4
  double kv_bytes_per_elem = 2.0;      // 2.0 = BF16/FP16, 1.0 = FP8 KV
  uint32_t tp_degree = 1;              // Tensor-parallel shard factor
  // Optional extensions for heterogeneous / conditional-memory models (e.g. DeepSeek-V4.1-Flash)
  double expert_weight_bytes_per_elem = 0.0;       // >0 overrides weight_bytes_per_elem for routed MoE experts (MXFP4=0.55)
  uint32_t prefill_layers = 0;                     // >0 overrides layer count for prefill-only CED encoder steps
  uint32_t kv_bytes_per_token_total_override = 0;  // >0 overrides total global KV bytes/token across model (CSA2 FP4=890)
  uint32_t attn_sparse_topk = 0;                   // >0 caps attended context length per token (CSA2 topk=512)
  double engram_table_gib = 0.0;                   // Static conditional N-gram memory table footprint (GiB)
  uint32_t engram_lookups_per_token = 0;           // Parallel N-gram hash lookups per token per Engram layer
  uint32_t engram_num_layers = 0;                  // Number of Engram injection layers (e.g. 2: layers 1 & 14)

  uint64_t dense_weight_bytes_per_layer() const {
    uint32_t tp = std::max(1u, tp_degree);
    // Q, K, V, O projections
    uint64_t q_proj = (uint64_t)hidden_dim * num_q_heads * head_dim;
    uint64_t kv_proj = 2ull * hidden_dim * num_kv_heads * head_dim;
    uint64_t o_proj = (uint64_t)num_q_heads * head_dim * hidden_dim;
    uint64_t params = q_proj + kv_proj + o_proj;
    if (!is_moe) {
      // SwiGLU FFN: Gate + Up + Down = 3 * hidden * dense_ffn
      params += 3ull * hidden_dim * dense_ffn_dim;
    } else {
      // Router gate + always-on shared experts
      params += (uint64_t)hidden_dim * num_experts;
      params += (uint64_t)shared_experts * 3ull * hidden_dim * expert_ffn_dim;
    }
    return (uint64_t)std::ceil((double)params * weight_bytes_per_elem / (double)tp);
  }

  uint64_t single_expert_bytes() const {
    if (!is_moe) return 0;
    uint32_t tp = std::max(1u, tp_degree);
    uint64_t params = 3ull * hidden_dim * expert_ffn_dim;
    double bpe = (expert_weight_bytes_per_elem > 0.0) ? expert_weight_bytes_per_elem : weight_bytes_per_elem;
    return (uint64_t)std::ceil((double)params * bpe / (double)tp);
  }

  uint32_t kv_bytes_per_token_per_layer() const {
    uint32_t tp = std::max(1u, tp_degree);
    if (kv_bytes_per_token_total_override > 0 && num_layers > 0) {
      double raw = (double)kv_bytes_per_token_total_override / (double)num_layers / (double)tp;
      return std::max<uint32_t>(16u, (uint32_t)std::ceil(raw));
    }
    double raw = 2.0 * (double)num_kv_heads * (double)head_dim * kv_bytes_per_elem / (double)tp;
    return std::max<uint32_t>(64u, (uint32_t)std::ceil(raw));
  }

  double total_weight_gib() const {
    uint32_t tp = std::max(1u, tp_degree);
    double per_layer = (double)dense_weight_bytes_per_layer() +
                       (is_moe ? (double)num_experts * (double)single_expert_bytes() : 0.0);
    double backbone_gib = (per_layer * (double)num_layers) / (1024.0 * 1024.0 * 1024.0);
    return backbone_gib + (engram_table_gib / (double)tp);
  }
};

inline std::string to_lower_str(std::string s) {
  for (char &c : s) c = (char)std::tolower((unsigned char)c);
  return s;
}

inline bool lookup_builtin_model(const std::string &raw_name, ModelSpec *out) {
  std::string k = to_lower_str(raw_name);
  ModelSpec m;
  if (k == "qwen3-1.7b" || k == "qwen3-1p7b") {
    m = {"qwen3-1.7b", false, 28, 2048, 6144, 0, 0, 0, 0, 16, 8, 128, 2.0, 2.0, 1};
  } else if (k == "qwen3-8b" || k == "qwen-8b") {
    m = {"qwen3-8b", false, 36, 4096, 12288, 0, 0, 0, 0, 32, 8, 128, 2.0, 2.0, 1};
  } else if (k == "llama3-8b" || k == "llama-3-8b" || k == "llama-8b") {
    m = {"llama3-8b", false, 32, 4096, 14336, 0, 0, 0, 0, 32, 8, 128, 2.0, 2.0, 1};
  } else if (k == "qwen2.5-32b" || k == "qwen-32b") {
    m = {"qwen2.5-32b", false, 64, 5120, 27648, 0, 0, 0, 0, 40, 8, 128, 2.0, 2.0, 1};
  } else if (k == "llama3-70b" || k == "llama-3-70b" || k == "llama-70b") {
    m = {"llama3-70b", false, 80, 8192, 28672, 0, 0, 0, 0, 64, 8, 128, 2.0, 2.0, 1};
  } else if (k == "llama3.1-405b" || k == "llama-405b") {
    m = {"llama3.1-405b", false, 126, 16384, 53248, 0, 0, 0, 0, 128, 8, 128, 2.0, 2.0, 1};
  } else if (k == "qwen3-30b-a3b" || k == "qwen3-30b") {
    m = {"qwen3-30b-a3b", true, 48, 2048, 0, 128, 8, 0, 768, 32, 4, 128, 2.0, 2.0, 1};
  } else if (k == "minimax-m2.5" || k == "minimax-m2.5-230b") {
    m = {"minimax-m2.5-230b", true, 60, 4096, 0, 256, 8, 0, 1536, 32, 8, 128, 1.0, 1.0, 1};
  } else if (k == "qwen3-235b-a22b" || k == "qwen3-235b") {
    m = {"qwen3-235b-a22b", true, 94, 4096, 0, 128, 8, 0, 1536, 64, 4, 128, 2.0, 2.0, 1};
  } else if (k == "qwen3.5-397b" || k == "qwen-397b") {
    m = {"qwen3.5-397b", true, 80, 5120, 0, 160, 8, 0, 2048, 40, 4, 128, 2.0, 2.0, 1};
  } else if (k == "deepseek-v3" || k == "deepseek-v3-671b") {
    m = {"deepseek-v3-671b", true, 61, 7168, 0, 256, 8, 1, 2048, 128, 4, 128, 1.0, 1.0, 1};
  } else if (k == "deepseek-v4.1-flash" || k == "deepseek-v4.1" || k == "ds-v4.1-flash") {
    // DeepSeek-V4.1-Flash: 40-layer CED (20 enc + 20 dec) 552B MoE (384 routed, top-6, 1 shared,
    // h=5120, ffn=2304, MXFP4 experts + FP8 dense) + 196B FP8 Engram tables (layers 1 & 14) + CSA2 FP4 KV (890 B/tok)
    m = {"deepseek-v4.1-flash", true, 40, 5120, 0, 384, 6, 1, 2304, 32, 4, 128, 1.0, 0.5, 1,
         0.55, 20, 890, 512, 189.0, 24, 2};
  } else {
    return false;
  }
  *out = m;
  return true;
}

// ============================================================================
// 2. GPU Compute & Memory Preset Catalog (V100, RTX4090, A100, H100, H200, B200)
// ============================================================================
struct GpuPreset {
  std::string name = "h200";
  double bf16_tflops = 989.0;
  double fp8_tflops = 1979.0;
  uint32_t default_hbm_stacks = 4;        // e.g. 4:2 HBM:HBF beside or 6:6 cascaded
  double hbm_bw_gbps_per_stack = 800.0;   // H200 4.8 TB/s across 6 stacks -> 0.8 TB/s/stack
  double hbm_gib_per_stack = 23.5;
  double kernel_launch_ns = 2500.0;
  double compute_utilization = 0.68;      // Calibrated Tensor-Core efficiency
  double active_gpu_power_w = 550.0;
};

inline bool lookup_gpu_preset(const std::string &raw_name, GpuPreset *out) {
  std::string k = to_lower_str(raw_name);
  if (k == "v100" || k == "qv100") {
    *out = {"v100", 125.0, 125.0, 4, 225.0, 8.0, 3500.0, 0.60, 250.0};
  } else if (k == "rtx4090" || k == "4090") {
    *out = {"rtx4090", 330.0, 660.0, 1, 1008.0, 24.0, 2800.0, 0.65, 350.0};
  } else if (k == "a100") {
    *out = {"a100", 312.0, 312.0, 5, 400.0, 16.0, 2800.0, 0.65, 336.0};
  } else if (k == "h100") {
    *out = {"h100", 989.0, 1979.0, 5, 670.0, 16.0, 2500.0, 0.68, 520.0};
  } else if (k == "h200") {
    *out = {"h200", 989.0, 1979.0, 4, 800.0, 22.0, 2400.0, 0.70, 550.0};
  } else if (k == "b200") {
    *out = {"b200", 2250.0, 4500.0, 8, 1000.0, 24.0, 2000.0, 0.72, 800.0};
  } else {
    return false;
  }
  return true;
}

// ============================================================================
// 3. Prefetch Policy Options
// ============================================================================
enum class PrefetchStrategy : uint8_t {
  NONE = 0,
  LAYER_LOOKAHEAD = 1,     // HBFetch-style 1..N layer lookahead into HBM DRAM
  PACED_STAGING = 2,       // SlipStream-style SSHR demand-paced Base-Die SRAM staging
  UNPACED_STREAM = 3,      // H3-style unpaced sequential Base-Die SRAM streaming
  PREFIX_KV_PREFETCH = 4   // Multi-turn / shared-prefix KV prefetch ahead of turn start
};

inline const char *prefetch_strategy_name(PrefetchStrategy p) {
  switch (p) {
    case PrefetchStrategy::NONE:               return "none";
    case PrefetchStrategy::LAYER_LOOKAHEAD:    return "layer_lookahead";
    case PrefetchStrategy::PACED_STAGING:      return "paced_staging";
    case PrefetchStrategy::UNPACED_STREAM:     return "unpaced_stream";
    case PrefetchStrategy::PREFIX_KV_PREFETCH: return "prefix_kv_prefetch";
  }
  return "none";
}

inline bool parse_prefetch_strategy(const std::string &s, PrefetchStrategy *out) {
  std::string k = to_lower_str(s);
  if (k == "none" || k == "off") { *out = PrefetchStrategy::NONE; return true; }
  if (k == "layer_lookahead" || k == "hbfetch" || k == "lookahead") {
    *out = PrefetchStrategy::LAYER_LOOKAHEAD; return true;
  }
  if (k == "paced_staging" || k == "slipstream" || k == "paced") {
    *out = PrefetchStrategy::PACED_STAGING; return true;
  }
  if (k == "unpaced_stream" || k == "h3" || k == "unpaced") {
    *out = PrefetchStrategy::UNPACED_STREAM; return true;
  }
  if (k == "prefix_kv_prefetch" || k == "prefix_kv" || k == "prefix") {
    *out = PrefetchStrategy::PREFIX_KV_PREFETCH; return true;
  }
  return false;
}

// ============================================================================
// 4. Serving Workload & Router Trace Structures
// ============================================================================
struct ServingRequestSpec {
  uint64_t req_id = 0;
  double arrival_ms = 0.0;
  uint32_t prompt_tokens = 512;
  uint32_t output_tokens = 32;
  uint32_t shared_prefix_tokens = 0;
  uint32_t prefix_group_id = 0;
};

struct ServingRequestResult {
  uint64_t req_id = 0;
  double arrival_ms = 0.0;
  double first_token_ms = 0.0;
  double finish_ms = 0.0;
  double ttft_ms = 0.0;
  double mean_tpot_ms = 0.0;
  uint32_t prompt_tokens = 0;
  uint32_t output_tokens = 0;
};

struct CalibrationProfile {
  bool enabled = false;
  double layer_overhead_us = 0.0;        // Fixed per-layer launch/norm/RoPE overhead (us)
  double gemm_compute_eff = 0.65;        // Effective Tensor-Core efficiency on QKV/O/FFN GEMMs
  double attn_compute_eff = 0.45;        // Effective Tensor-Core efficiency on causal Attention FLOPs
  double hbm_weight_bw_eff = 0.80;       // Effective HBM/GDDR BW efficiency streaming weights
  double hbm_kv_bw_eff = 0.55;           // Effective HBM/GDDR BW efficiency streaming KV cache
  double step_fixed_overhead_us = 0.0;   // Per-step LM-head + sampler + scheduler overhead (us)
};

struct ServingSimConfig {
  ModelSpec model;
  GpuPreset gpu;
  HeteroConfig hetero;
  LayoutConfig layout;
  CalibrationProfile cal;
  std::string op_profile_csv;               // Optional sparse-anchor calibrated operator CSV

  uint32_t num_hbf_stacks = 2;              // Scales HBF channels = num_hbf_stacks * 16 (SG2/3) or * 8 (SG1)
  PrefetchStrategy prefetch = PrefetchStrategy::NONE;
  uint32_t lookahead_layers = 1;            // 1..3 layers lookahead
  double router_pred_accuracy = 0.82;       // MoE cross-layer router prediction accuracy [0..1]
  double expert_zipf_alpha = 1.15;          // Skewness of expert activation (higher = hotter top experts)
  double staging_buffer_mb = 40.0;          // Base-die SRAM size for SlipStream / H3 (e.g. 16, 40, 320 MB)
  double hbm_expert_cache_gib = 16.0;       // HBM expert staging/page pool size
  double prefix_prefetch_lead_us = 250.0;   // Lead time for shared-prefix KV prefetch

  // vLLM scheduler parameters
  uint32_t max_batch_size = 16;
  uint32_t chunked_prefill_tokens = 1024;

  // Synthetic workload parameters (used when request_trace_csv is empty)
  std::string request_trace_csv;
  std::string router_trace_csv;
  std::string calibration_scale_str;        // Optional compute scale factor
  double compute_calibration_scale = 1.0;
  uint32_t num_requests = 8;
  double arrival_rate_rps = 8.0;            // Poisson arrival rate (requests/sec; <=0 means all at t=0)
  uint32_t default_prompt_tokens = 1024;
  uint32_t default_output_tokens = 16;
  uint32_t default_shared_prefix_tokens = 0;

  // Performance / fidelity control:
  // Simulates up to `max_sim_pages_per_layer` physical 4 KiB page events per layer on
  // HeteroMemMgr + libhbf (preserving exact channel distribution & cache-to-working-set
  // ratio) and scales steady-state streaming delta cleanly for 100B-671B models.
  // Set to 0 for unscaled 1:1 every-single-page simulation.
  uint32_t max_sim_pages_per_layer = 2048;
  uint32_t sim_layer_cap = 16;              // Simulate up to K representative layers/step & scale cleanly (0 = all layers)
  uint32_t rng_seed = 42;
};

struct ServingSummary {
  std::string model_name;
  std::string gpu_name;
  std::string paradigm_name;
  std::string topology_name;
  std::string layout_name;
  std::string prefetch_name;

  uint32_t num_requests = 0;
  uint64_t total_prompt_tokens = 0;
  uint64_t total_output_tokens = 0;
  uint32_t scheduler_steps = 0;

  double total_time_ms = 0.0;
  double output_throughput_tok_s = 0.0;
  double total_throughput_tok_s = 0.0;
  double mean_ttft_ms = 0.0;
  double p50_ttft_ms = 0.0;
  double p99_ttft_ms = 0.0;
  double mean_tpot_ms = 0.0;
  double p50_tpot_ms = 0.0;
  double p99_tpot_ms = 0.0;

  double total_compute_ms = 0.0;
  double total_exposed_mem_stall_ms = 0.0;
  double avg_active_experts_per_layer = 0.0;
  double channel_load_imbalance_ratio = 1.0;  // max_ch_reads / mean_ch_reads
  double kv_read_amplification = 1.0;         // physical HBF/HBM bytes read / logical KV bytes

  double total_energy_j = 0.0;
  double energy_j_per_output_token = 0.0;

  HeteroStats hetero;
  std::vector<ServingRequestResult> per_request;
};

// ============================================================================
// CSV Parsing Helpers (Request Trace, Router Trace, Raw Memory Trace)
// ============================================================================
inline std::string trim_ws(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace((unsigned char)s[a])) ++a;
  while (b > a && std::isspace((unsigned char)s[b - 1])) --b;
  return s.substr(a, b - a);
}

inline std::vector<std::string> split_char(const std::string &s, char delim) {
  std::vector<std::string> out;
  std::stringstream ss(s);
  std::string item;
  while (std::getline(ss, item, delim)) out.push_back(trim_ws(item));
  return out;
}

inline bool load_serving_requests_csv(const std::string &path,
                                      std::vector<ServingRequestSpec> *out,
                                      std::string *err) {
  std::ifstream f(path);
  if (!f.is_open()) {
    if (err) *err = "cannot open request trace CSV: " + path;
    return false;
  }
  out->clear();
  std::string line;
  bool first = true;
  uint64_t auto_id = 1;
  while (std::getline(f, line)) {
    std::string t = trim_ws(line);
    if (t.empty() || t[0] == '#') continue;
    auto cols = split_char(t, ',');
    if (first && !cols.empty() && !std::isdigit((unsigned char)cols[0][0])) {
      first = false;
      continue;  // header row
    }
    first = false;
    if (cols.size() < 3) continue;
    ServingRequestSpec r;
    if (cols.size() == 3) {
      r.req_id = auto_id++;
      r.arrival_ms = std::stod(cols[0]);
      r.prompt_tokens = (uint32_t)std::stoul(cols[1]);
      r.output_tokens = (uint32_t)std::stoul(cols[2]);
    } else {
      r.req_id = std::stoull(cols[0]);
      r.arrival_ms = std::stod(cols[1]);
      r.prompt_tokens = (uint32_t)std::stoul(cols[2]);
      r.output_tokens = (uint32_t)std::stoul(cols[3]);
      if (cols.size() >= 5 && !cols[4].empty())
        r.shared_prefix_tokens = (uint32_t)std::stoul(cols[4]);
      if (cols.size() >= 6 && !cols[5].empty())
        r.prefix_group_id = (uint32_t)std::stoul(cols[5]);
    }
    r.prompt_tokens = std::max(1u, r.prompt_tokens);
    r.output_tokens = std::max(1u, r.output_tokens);
    out->push_back(r);
  }
  std::sort(out->begin(), out->end(), [](const ServingRequestSpec &a, const ServingRequestSpec &b) {
    return a.arrival_ms < b.arrival_ms;
  });
  return !out->empty();
}

// Optional Router Trace CSV: `step,layer,e0;e1;e2...`
using RouterTraceMap = std::map<std::pair<uint32_t, uint32_t>, std::vector<uint32_t>>;

inline bool load_router_trace_csv(const std::string &path,
                                  RouterTraceMap *out,
                                  std::string *err) {
  std::ifstream f(path);
  if (!f.is_open()) {
    if (err) *err = "cannot open router trace CSV: " + path;
    return false;
  }
  out->clear();
  std::string line;
  bool first = true;
  while (std::getline(f, line)) {
    std::string t = trim_ws(line);
    if (t.empty() || t[0] == '#') continue;
    auto cols = split_char(t, ',');
    if (first && !cols.empty() && !std::isdigit((unsigned char)cols[0][0])) {
      first = false;
      continue;
    }
    first = false;
    if (cols.size() < 3) continue;
    uint32_t step = (uint32_t)std::stoul(cols[0]);
    uint32_t layer = (uint32_t)std::stoul(cols[1]);
    std::vector<uint32_t> exps;
    for (const auto &es : split_char(cols[2], ';')) {
      if (!es.empty()) exps.push_back((uint32_t)std::stoul(es));
    }
    if (!exps.empty()) (*out)[{step, layer}] = std::move(exps);
  }
  return true;
}

inline bool load_calibration_profile_csv(const std::string &path,
                                         CalibrationProfile *out,
                                         std::string *err) {
  std::ifstream f(path);
  if (!f.is_open()) {
    if (err) *err = "cannot open operator calibration profile CSV: " + path;
    return false;
  }
  CalibrationProfile p = *out;
  p.enabled = true;
  std::string line;
  while (std::getline(f, line)) {
    std::string t = trim_ws(line);
    if (t.empty() || t[0] == '#') continue;
    auto cols = split_char(t, ',');
    if (cols.size() < 2) continue;
    std::string k = to_lower_str(cols[0]);
    if (k == "key" || k == "param" || k == "parameter") continue;
    double v = std::stod(cols[1]);
    if (k == "layer_overhead_us") p.layer_overhead_us = std::max(0.0, v);
    else if (k == "gemm_compute_eff") p.gemm_compute_eff = std::max(0.01, std::min(1.5, v));
    else if (k == "attn_compute_eff") p.attn_compute_eff = std::max(0.01, std::min(1.5, v));
    else if (k == "hbm_weight_bw_eff") p.hbm_weight_bw_eff = std::max(0.01, std::min(1.5, v));
    else if (k == "hbm_kv_bw_eff") p.hbm_kv_bw_eff = std::max(0.01, std::min(1.5, v));
    else if (k == "step_fixed_overhead_us") p.step_fixed_overhead_us = std::max(0.0, v);
  }
  *out = p;
  return true;
}

// ============================================================================
// 5. LlmServingEngine: Closed-Loop Continuous Batching + HeteroMemMgr Driver
// ============================================================================
class LlmServingEngine {
 public:
  explicit LlmServingEngine(const ServingSimConfig &cfg) : m_cfg(cfg) {}

  ServingSummary run(std::string *err = nullptr) {
    ServingSummary sum = {};
    sum.model_name = m_cfg.model.name;
    sum.gpu_name = m_cfg.gpu.name;
    sum.topology_name = (m_cfg.hetero.topology == PackagingTopology::CASCADED) ? "cascaded" : "beside";
    sum.layout_name = layout_policy_name(m_cfg.layout.policy);
    sum.prefetch_name = prefetch_strategy_name(m_cfg.prefetch);

    // 1. Prepare workload requests
    std::vector<ServingRequestSpec> reqs;
    if (!m_cfg.request_trace_csv.empty()) {
      if (!load_serving_requests_csv(m_cfg.request_trace_csv, &reqs, err)) return sum;
    } else {
      std::mt19937 rng(m_cfg.rng_seed);
      std::exponential_distribution<double> exp_dist(
          m_cfg.arrival_rate_rps > 0.0 ? m_cfg.arrival_rate_rps : 1.0);
      double t_ms = 0.0;
      for (uint32_t i = 0; i < std::max(1u, m_cfg.num_requests); ++i) {
        if (i > 0 && m_cfg.arrival_rate_rps > 0.0) {
          t_ms += exp_dist(rng) * 1000.0;
        }
        ServingRequestSpec r;
        r.req_id = i + 1;
        r.arrival_ms = t_ms;
        r.prompt_tokens = m_cfg.default_prompt_tokens;
        r.output_tokens = m_cfg.default_output_tokens;
        r.shared_prefix_tokens = std::min(m_cfg.default_shared_prefix_tokens, r.prompt_tokens / 2);
        r.prefix_group_id = (r.shared_prefix_tokens > 0) ? (i / 2 + 1) : 0;
        reqs.push_back(r);
      }
    }

    RouterTraceMap router_trace;
    if (!m_cfg.router_trace_csv.empty()) {
      if (!load_router_trace_csv(m_cfg.router_trace_csv, &router_trace, err)) return sum;
    }

    CalibrationProfile cal = m_cfg.cal;
    if (!m_cfg.op_profile_csv.empty()) {
      if (!load_calibration_profile_csv(m_cfg.op_profile_csv, &cal, err)) return sum;
    }

    // 2. Configure multi-stack HBF & HBM HeteroConfig consistently with strategies
    HeteroConfig hcfg = m_cfg.hetero;
    uint32_t ch_per_stack = (hcfg.hbf.speed_grade == 1) ? 8u : 16u;
    uint32_t total_hbf_ch = std::max(1u, m_cfg.num_hbf_stacks) * ch_per_stack;
    hcfg.hbf.num_channels = total_hbf_ch;
    hcfg.hbf.max_active_planes_total = std::max(1u, m_cfg.num_hbf_stacks) * 2048u;
    // Always use page-interleaved channel indexing inside libhbf so LayoutMapper's
    // compose_channel_page_addr steers each page to its exact target channel.
    hcfg.hbf.channel_map_mode = 0;

    // Map prefetch strategy onto HeteroConfig paradigm if needed
    if (m_cfg.prefetch == PrefetchStrategy::PACED_STAGING) {
      hcfg.paradigm = AccessParadigm::BASE_DIE_STAGING;
      hcfg.staging_demand_paced = true;
    } else if (m_cfg.prefetch == PrefetchStrategy::UNPACED_STREAM) {
      hcfg.paradigm = AccessParadigm::BASE_DIE_STAGING;
      hcfg.staging_demand_paced = false;
    } else if (m_cfg.prefetch == PrefetchStrategy::LAYER_LOOKAHEAD &&
               hcfg.paradigm == AccessParadigm::FLAT_PEER) {
      hcfg.paradigm = AccessParadigm::ASYNC_PREFETCH;
    }

    switch (hcfg.paradigm) {
      case AccessParadigm::FLAT_PEER:        sum.paradigm_name = "flat"; break;
      case AccessParadigm::VIRTUAL_PAGING:   sum.paradigm_name = "paging"; break;
      case AccessParadigm::ASYNC_PREFETCH:   sum.paradigm_name = "async_prefetch"; break;
      case AccessParadigm::BASE_DIE_STAGING: sum.paradigm_name = "base_die_staging"; break;
    }

    // Compute per-layer page scale factor so giant 70B-671B models finish in ~1s while
    // preserving exact cache-to-working-set ratio and channel load balance.
    uint32_t pg_bytes = std::max(4096u, hcfg.hbf.page_bytes);
    uint64_t typ_layer_weight_bytes =
        m_cfg.model.is_moe
            ? ((uint64_t)std::max(1u, m_cfg.model.top_k_experts) * 2ull * m_cfg.model.single_expert_bytes())
            : m_cfg.model.dense_weight_bytes_per_layer();
    uint64_t typ_layer_pages = std::max<uint64_t>(1ull, (typ_layer_weight_bytes + pg_bytes - 1) / pg_bytes);
    double page_downsample = 1.0;
    if (m_cfg.max_sim_pages_per_layer > 0 && typ_layer_pages > m_cfg.max_sim_pages_per_layer) {
      page_downsample = (double)typ_layer_pages / (double)m_cfg.max_sim_pages_per_layer;
    }

    // Scale buffer/frame pools identically by `page_downsample` AND `(sim_layers / total_layers)`
    // so working-set-to-buffer capacity ratios remain 100% invariant!
    uint32_t total_layers = std::max(1u, m_cfg.model.num_layers);
    uint32_t sim_layers = (m_cfg.sim_layer_cap > 0 && m_cfg.sim_layer_cap < total_layers)
                              ? m_cfg.sim_layer_cap
                              : total_layers;
    double layer_scale = (double)total_layers / (double)sim_layers;
    double cap_scale = page_downsample * layer_scale;

    uint64_t raw_hbm_pool_frames =
        (uint64_t)((m_cfg.hbm_expert_cache_gib * 1024.0 * 1024.0 * 1024.0) / (double)hcfg.effective_page_bytes());
    hcfg.hbm_page_frames = std::max<uint64_t>(64ull, (uint64_t)std::ceil((double)raw_hbm_pool_frames / cap_scale));
    hcfg.prefetch_buffer_blocks = hcfg.hbm_page_frames;

    uint64_t raw_staging_frames =
        (uint64_t)((m_cfg.staging_buffer_mb * 1024.0 * 1024.0) / (double)pg_bytes);
    hcfg.staging_buffer_frames = std::max<uint64_t>(16ull, (uint64_t)std::ceil((double)raw_staging_frames / page_downsample));
    hcfg.sshr_max_inflight_pages = std::max<uint64_t>(16ull, (uint64_t)std::ceil(9720.0 / page_downsample));

    LayoutConfig lcfg = m_cfg.layout;
    lcfg.num_channels = total_hbf_ch;
    lcfg.page_bytes = pg_bytes;
    LayoutMapper mapper(lcfg);
    HeteroMemMgr mgr(hcfg);

    // Build Zipf expert distribution for MoE
    std::mt19937 rng(m_cfg.rng_seed + 1337);
    std::vector<double> zipf_weights;
    if (m_cfg.model.is_moe && m_cfg.model.num_experts > 0) {
      zipf_weights.resize(m_cfg.model.num_experts);
      for (uint32_t e = 0; e < m_cfg.model.num_experts; ++e) {
        zipf_weights[e] = 1.0 / std::pow((double)(e + 1), std::max(0.01, m_cfg.expert_zipf_alpha));
      }
    }
    std::discrete_distribution<uint32_t> exp_dist(
        zipf_weights.empty() ? std::initializer_list<double>{1.0} : std::initializer_list<double>{});
    if (!zipf_weights.empty()) {
      exp_dist = std::discrete_distribution<uint32_t>(zipf_weights.begin(), zipf_weights.end());
    }

    auto sample_layer_experts = [&](uint32_t step_idx, uint32_t layer_idx, uint32_t active_toks) {
      std::vector<uint32_t> res;
      if (!m_cfg.model.is_moe || m_cfg.model.num_experts == 0) return res;
      auto tit = router_trace.find({step_idx, layer_idx});
      if (tit != router_trace.end()) return tit->second;

      std::set<uint32_t> uniq;
      // Union of top-K experts across active batch tokens (cap prefill burst union realistically)
      uint32_t routing_tokens = std::min<uint32_t>(active_toks, std::max(1u, m_cfg.max_batch_size));
      uint32_t target_picks = routing_tokens * std::max(1u, m_cfg.model.top_k_experts);
      for (uint32_t t = 0; t < target_picks && uniq.size() < m_cfg.model.num_experts; ++t) {
        // Permute hot-expert rank slightly per layer while preserving Zipf skewness
        uint32_t rank = exp_dist(rng);
        uint32_t eid = (rank + layer_idx * 3u) % m_cfg.model.num_experts;
        uniq.insert(eid);
      }
      res.assign(uniq.begin(), uniq.end());
      return res;
    };

    // Per-channel read histogram to measure real channel load imbalance!
    std::vector<uint64_t> ch_read_counts(total_hbf_ch, 0);
    uint64_t logical_kv_read_bytes = 0;
    uint64_t physical_kv_read_bytes = 0;
    uint64_t sum_active_experts = 0;
    uint64_t expert_layer_samples = 0;

    // 3. Continuous-Batching + Chunked-Prefill State Machine
    struct ActiveSeq {
      ServingRequestSpec spec;
      uint32_t prefilled_tokens = 0;
      uint32_t generated_tokens = 0;
      bool prefill_done = false;
      bool prefix_prefetched = false;
      double first_token_ns = 0.0;
      double finish_ns = 0.0;
    };

    std::vector<ActiveSeq> all_seqs(reqs.size());
    for (size_t i = 0; i < reqs.size(); ++i) {
      all_seqs[i].spec = reqs[i];
      if (reqs[i].shared_prefix_tokens > 0) {
        // Shared prefix KV already exists in backing memory; starts prefill from prefix offset
        all_seqs[i].prefilled_tokens = std::min(reqs[i].shared_prefix_tokens, reqs[i].prompt_tokens - 1);
      }
    }

    size_t next_admit = 0;
    std::vector<size_t> running;
    size_t completed_cnt = 0;
    double now_ns = reqs.empty() ? 0.0 : reqs[0].arrival_ms * 1e6;
    double sim_clock_ns = now_ns;
    uint32_t step_idx = 0;

    uint32_t dense_pages_sim = std::max<uint32_t>(
        1u, (uint32_t)std::ceil(((double)m_cfg.model.dense_weight_bytes_per_layer() / pg_bytes) / page_downsample));
    uint32_t exp_pages_sim = m_cfg.model.is_moe
        ? std::max<uint32_t>(1u, (uint32_t)std::ceil(((double)m_cfg.model.single_expert_bytes() / pg_bytes) / page_downsample))
        : 0u;
    uint32_t kv_bpt = m_cfg.model.kv_bytes_per_token_per_layer();

    while (completed_cnt < all_seqs.size()) {
      // Admit any requests that have arrived by `now_ns`
      while (next_admit < all_seqs.size() &&
             running.size() < m_cfg.max_batch_size &&
             all_seqs[next_admit].spec.arrival_ms * 1e6 <= now_ns + 1.0) {
        ActiveSeq &sq = all_seqs[next_admit];
        if (m_cfg.prefetch == PrefetchStrategy::PREFIX_KV_PREFETCH &&
            sq.spec.shared_prefix_tokens > 0 && !sq.prefix_prefetched) {
          double pf_t = std::max(0.0, std::max(sim_clock_ns, sq.spec.arrival_ms * 1e6) - m_cfg.prefix_prefetch_lead_us * 1e3);
          std::vector<LayoutMapper::KvAccessSpan> kv_spans;
          for (uint32_t l = 0; l < sim_layers; ++l) {
            mapper.build_kv_read_requests(sq.spec.prefix_group_id, l, total_layers,
                                          sq.spec.shared_prefix_tokens, kv_bpt, &kv_spans);
            for (const auto &sp : kv_spans) mgr.issue_prefetch(sp.addr, sp.bytes, pf_t);
          }
          sq.prefix_prefetched = true;
        }
        running.push_back(next_admit++);
      }

      if (running.empty() && next_admit < all_seqs.size()) {
        now_ns = std::max(now_ns, all_seqs[next_admit].spec.arrival_ms * 1e6);
        sim_clock_ns = std::max(sim_clock_ns, now_ns);
        continue;
      }
      if (running.empty()) break;
      sim_clock_ns = std::max(sim_clock_ns, now_ns);

      // Determine each running request's token chunk for this step
      struct StepItem {
        size_t seq_idx;
        uint32_t new_tokens;
        uint32_t ctx_len_before;
        bool is_prefill;
      };
      std::vector<StepItem> batch;
      uint32_t budget = std::max(1u, m_cfg.chunked_prefill_tokens);
      // Decode requests get 1 token each first (continuous batching priority)
      for (size_t idx : running) {
        ActiveSeq &sq = all_seqs[idx];
        if (sq.prefill_done) {
          uint32_t ctx = sq.spec.prompt_tokens + sq.generated_tokens;
          batch.push_back({idx, 1u, ctx, false});
          if (budget > 1) budget--;
        }
      }
      // Remaining token budget serves prefill chunks
      for (size_t idx : running) {
        ActiveSeq &sq = all_seqs[idx];
        if (!sq.prefill_done && budget > 0) {
          uint32_t rem = sq.spec.prompt_tokens - sq.prefilled_tokens;
          uint32_t chunk = std::min(rem, budget);
          batch.push_back({idx, chunk, sq.prefilled_tokens, true});
          budget -= chunk;
        }
      }

      uint32_t total_step_tokens = 0;
      uint64_t total_attn_ctx_tokens = 0;
      uint64_t total_causal_attn_pairs = 0;  // Sum over items of new_tokens * (2*ctx_before + new_tokens)
      bool step_all_prefill = !batch.empty();
      for (const auto &it : batch) {
        if (!it.is_prefill) step_all_prefill = false;
        total_step_tokens += it.new_tokens;
        uint32_t eff_ctx_before = it.ctx_len_before;
        if (m_cfg.model.attn_sparse_topk > 0) {
          // CSA2: sliding window + top-K sparse index bounds effective attended context
          eff_ctx_before = std::min<uint32_t>(eff_ctx_before, m_cfg.model.attn_sparse_topk + 512u);
        }
        total_attn_ctx_tokens += (uint64_t)eff_ctx_before + it.new_tokens;
        total_causal_attn_pairs += (uint64_t)it.new_tokens *
                                   (2ull * (uint64_t)eff_ctx_before + (uint64_t)it.new_tokens);
      }
      double step_layer_scale = (step_all_prefill && m_cfg.model.prefill_layers > 0)
                                    ? ((double)m_cfg.model.prefill_layers / (double)sim_layers)
                                    : layer_scale;

      // Pre-sample experts for all simulated layers in this step so layer `l` can prefetch `l + lookahead`
      std::vector<std::vector<uint32_t>> step_experts(sim_layers);
      for (uint32_t l = 0; l < sim_layers; ++l) {
        step_experts[l] = sample_layer_experts(step_idx, l, total_step_tokens);
        if (m_cfg.model.is_moe) {
          sum_active_experts += step_experts[l].size();
          expert_layer_samples++;
        }
      }

      double step_compute_ns = 0.0;
      double step_exposed_mem_ns = 0.0;
      double step_wall_unscaled_ns = 0.0;

      // Execute simulated layers sequentially with exact 1-layer inter-layer timing
      for (uint32_t l = 0; l < sim_layers; ++l) {
        double layer_start_ns = sim_clock_ns;
        double max_mem_done_ns = layer_start_ns;
        uint64_t pending_layer_demand = 0;
        uint64_t hits_before = mgr.hbm_hits_count();
        uint64_t misses_before = mgr.hbf_misses_count();
        std::vector<uint64_t> layer_ch_reads(total_hbf_ch, 0);

        // Compute analytical/calibrated GPU compute window for this layer
        double eff_tflops = (m_cfg.model.weight_bytes_per_elem <= 1.05)
                                ? m_cfg.gpu.fp8_tflops
                                : m_cfg.gpu.bf16_tflops;
        double ops_per_ns = std::max(1.0, eff_tflops * 1e3 * m_cfg.gpu.compute_utilization);
        // Attention QKV/O + exact causal score/context FLOPs (O(S^2) in prefill, O(L) in decode)
        uint64_t qkvo_flops = 2ull * total_step_tokens *
                              ((uint64_t)m_cfg.model.hidden_dim *
                               (2ull * m_cfg.model.num_q_heads + 2ull * m_cfg.model.num_kv_heads) *
                               m_cfg.model.head_dim) /
                              std::max(1u, m_cfg.model.tp_degree);
        uint64_t attn_flops = 2ull * total_causal_attn_pairs * m_cfg.model.num_q_heads *
                              m_cfg.model.head_dim / std::max(1u, m_cfg.model.tp_degree);
        uint64_t ffn_flops = 0;
        if (!m_cfg.model.is_moe) {
          ffn_flops = 6ull * total_step_tokens * m_cfg.model.hidden_dim *
                      m_cfg.model.dense_ffn_dim / std::max(1u, m_cfg.model.tp_degree);
        } else {
          ffn_flops = 6ull * total_step_tokens * std::max(1u, m_cfg.model.top_k_experts + m_cfg.model.shared_experts) *
                      m_cfg.model.hidden_dim * m_cfg.model.expert_ffn_dim /
                      std::max(1u, m_cfg.model.tp_degree);
        }
        double layer_compute_ns =
            (m_cfg.gpu.kernel_launch_ns * 2.0 + (double)(qkvo_flops + attn_flops + ffn_flops) / ops_per_ns) *
            m_cfg.compute_calibration_scale;
        double cal_fixed_ns = 0.0;
        double cal_active_gpu_ns = 0.0;
        if (cal.enabled) {
          double total_hbm_bw_bpns = std::max(1.0, (double)hcfg.hbm.num_stacks * hcfg.hbm.bw_gbps_per_stack);
          double gemm_ops_ns = std::max(1.0, eff_tflops * 1e3 * cal.gemm_compute_eff);
          double attn_ops_ns = std::max(1.0, eff_tflops * 1e3 * cal.attn_compute_eff);
          double gemm_comp_ns = (double)(qkvo_flops + ffn_flops) / gemm_ops_ns;
          double attn_comp_ns = (double)attn_flops / attn_ops_ns;

          bool weights_in_hbf = m_cfg.model.is_moe ? hcfg.place_experts_in_hbf : hcfg.place_dense_in_hbf;
          uint64_t layer_w_bytes = m_cfg.model.dense_weight_bytes_per_layer() +
                                   (m_cfg.model.is_moe
                                        ? (uint64_t)step_experts[l].size() * m_cfg.model.single_expert_bytes()
                                        : 0ull);
          double hbm_w_ns = (!weights_in_hbf)
                                ? ((double)layer_w_bytes / (total_hbm_bw_bpns * cal.hbm_weight_bw_eff))
                                : 0.0;
          uint64_t layer_kv_bytes = (total_attn_ctx_tokens + total_step_tokens) * (uint64_t)kv_bpt;
          double hbm_kv_ns = (!hcfg.place_kv_in_hbf)
                                 ? ((double)layer_kv_bytes / (total_hbm_bw_bpns * cal.hbm_kv_bw_eff))
                                 : 0.0;
          cal_fixed_ns = cal.layer_overhead_us * 1e3;
          cal_active_gpu_ns = std::max(gemm_comp_ns, hbm_w_ns) + std::max(attn_comp_ns, hbm_kv_ns);
          layer_compute_ns = (cal_fixed_ns + cal_active_gpu_ns) * m_cfg.compute_calibration_scale;
        }

        // (A) Issue Lookahead / Staging Prefetches!
        if (m_cfg.prefetch == PrefetchStrategy::LAYER_LOOKAHEAD) {
          for (uint32_t d = 1; d <= m_cfg.lookahead_layers && l + d < sim_layers; ++d) {
            if (d > 1 && l > 0) continue;  // layers l+2.. already queued at l=0, queue l+lookahead each layer
            uint32_t tl = l + d;
            if (!m_cfg.model.is_moe && hcfg.place_dense_in_hbf) {
              for (uint32_t p = 0; p < dense_pages_sim; ++p) {
                uint64_t a = mapper.dense_weight_page_addr(tl, p, dense_pages_sim);
                mgr.issue_prefetch(a, pg_bytes, layer_start_ns + (double)p * 4.0);
              }
            } else if (m_cfg.model.is_moe) {
              for (size_t ei = 0; ei < step_experts[tl].size(); ++ei) {
                uint32_t eid = step_experts[tl][ei];
                // Deterministic prediction hit check with probability `router_pred_accuracy`
                double u = (double)((tl * 977u + ei * 131u + step_idx * 37u) % 1000u) / 1000.0;
                if (u >= m_cfg.router_pred_accuracy) continue;  // mispredicted -> demand miss at tl
                if (mapper.is_expert_pinned_in_hbm(eid, m_cfg.model.num_experts)) continue;
                for (uint32_t p = 0; p < exp_pages_sim; ++p) {
                  uint64_t a = mapper.expert_weight_page_addr(tl, eid, m_cfg.model.num_experts, p, exp_pages_sim);
                  mgr.issue_prefetch(a, pg_bytes, layer_start_ns + 500.0 + (double)(ei * exp_pages_sim + p) * 4.0);
                }
              }
            }
          }
        } else if (m_cfg.prefetch == PrefetchStrategy::PACED_STAGING ||
                   m_cfg.prefetch == PrefetchStrategy::UNPACED_STREAM) {
          // Base-Die SRAM staging (SlipStream vs H3):
          // SlipStream replays exact demand stream with SSHR pacing; H3 streams sequential addresses unpaced!
          double lead_ns = std::max(0.0, layer_start_ns - (l > 0 ? 18000.0 : 0.0));
          if (!m_cfg.model.is_moe) {
            uint32_t stream_span = (m_cfg.prefetch == PrefetchStrategy::UNPACED_STREAM)
                                       ? dense_pages_sim * 2u  // unpaced stream overruns beyond current kernel
                                       : dense_pages_sim;
            for (uint32_t p = 0; p < stream_span; ++p) {
              uint32_t tl = (l + p / std::max(1u, dense_pages_sim)) % sim_layers;
              uint32_t tp = p % std::max(1u, dense_pages_sim);
              uint64_t a = mapper.dense_weight_page_addr(tl, tp, dense_pages_sim);
              mgr.issue_prefetch(a, pg_bytes, lead_ns + (double)p * 2.0);
            }
          } else {
            if (m_cfg.prefetch == PrefetchStrategy::PACED_STAGING) {
              // SlipStream stages exact routed experts in demand order
              for (size_t ei = 0; ei < step_experts[l].size(); ++ei) {
                uint32_t eid = step_experts[l][ei];
                if (mapper.is_expert_pinned_in_hbm(eid, m_cfg.model.num_experts)) continue;
                for (uint32_t p = 0; p < exp_pages_sim; ++p) {
                  uint64_t a = mapper.expert_weight_page_addr(l, eid, m_cfg.model.num_experts, p, exp_pages_sim);
                  mgr.issue_prefetch(a, pg_bytes, lead_ns + (double)(ei * exp_pages_sim + p) * 2.0);
                }
              }
            } else {
              // H3 unpaced address-order stream blindly prefetches consecutive expert IDs 0, 1, 2...
              uint32_t blind_exps = std::min<uint32_t>(m_cfg.model.num_experts,
                                                       (uint32_t)step_experts[l].size() * 3u);
              for (uint32_t eid = 0; eid < blind_exps; ++eid) {
                for (uint32_t p = 0; p < exp_pages_sim; ++p) {
                  uint64_t a = mapper.expert_weight_page_addr(l, eid, m_cfg.model.num_experts, p, exp_pages_sim);
                  mgr.issue_prefetch(a, pg_bytes, lead_ns + (double)(eid * exp_pages_sim + p) * 2.0);
                }
              }
            }
          }
        }

        // (A2) Engram Conditional N-gram Memory (e.g. DeepSeek-V4.1-Flash layers 1 & 14)
        // Token N-gram hashes are deterministic before the layer runs -> prefetchable ahead of time!
        bool is_engram_layer = false;
        if (m_cfg.model.engram_num_layers > 0 && m_cfg.model.engram_lookups_per_token > 0) {
          uint32_t second_eng_l = std::min<uint32_t>(14u, sim_layers > 2 ? sim_layers - 1 : 0);
          is_engram_layer = (l == 1u && sim_layers > 1) ||
                            (m_cfg.model.engram_num_layers >= 2 && l == second_eng_l && second_eng_l != 1u);
          // Prefetch Engram lookups 1 layer ahead when lookahead/staging prefetch is enabled
          bool next_is_engram = ((l + 1u) == 1u && sim_layers > 1) ||
                                (m_cfg.model.engram_num_layers >= 2 && (l + 1u) == second_eng_l && second_eng_l != 1u);
          if (next_is_engram &&
              (m_cfg.prefetch == PrefetchStrategy::LAYER_LOOKAHEAD ||
               m_cfg.prefetch == PrefetchStrategy::PACED_STAGING)) {
            uint32_t n_engram_reads = std::min<uint32_t>(
                total_step_tokens * m_cfg.model.engram_lookups_per_token, 2048u);
            for (uint32_t k = 0; k < n_engram_reads; ++k) {
              uint64_t bkt = ((uint64_t)step_idx * 1315423911ull) ^ ((uint64_t)(l + 1u) * 2654435761ull) ^ (uint64_t)k;
              uint64_t a = mapper.engram_lookup_page_addr(l + 1u, bkt);
              mgr.issue_prefetch(a, pg_bytes, layer_start_ns + 400.0 + (double)k * 3.0);
            }
          }
          if (is_engram_layer) {
            uint32_t n_engram_reads = std::min<uint32_t>(
                total_step_tokens * m_cfg.model.engram_lookups_per_token, 2048u);
            for (uint32_t k = 0; k < n_engram_reads; ++k) {
              uint64_t bkt = ((uint64_t)step_idx * 1315423911ull) ^ ((uint64_t)l * 2654435761ull) ^ (uint64_t)k;
              uint64_t a = mapper.engram_lookup_page_addr(l, bkt);
              if (hcfg.place_engram_in_hbf) {
                uint32_t cid = (uint32_t)((a / pg_bytes) % total_hbf_ch);
                ch_read_counts[cid]++;
                layer_ch_reads[cid]++;
              }
              HeteroRequest er;
              er.addr = a;
              er.bytes = pg_bytes;
              er.op = OpType::READ;
              er.region = TensorRegion::ENGRAM_TABLE;
              er.arrival_ns = layer_start_ns + 120.0 + (double)k * 3.0;
              pending_layer_demand++;
              mgr.submit(er, [&](const HeteroCompletion &c) {
                if (c.complete_ns > max_mem_done_ns) max_mem_done_ns = c.complete_ns;
                if (pending_layer_demand > 0) pending_layer_demand--;
              });
            }
          }
        }
        (void)is_engram_layer;

        // (B) Submit Demand Dense Weight Reads
        for (uint32_t p = 0; p < dense_pages_sim; ++p) {
          uint64_t a = mapper.dense_weight_page_addr(l, p, dense_pages_sim);
          if (hcfg.place_dense_in_hbf) {
            uint32_t cid = (uint32_t)((a / pg_bytes) % total_hbf_ch);
            ch_read_counts[cid]++;
            layer_ch_reads[cid]++;
          }
          HeteroRequest r;
          r.addr = a;
          r.bytes = pg_bytes;
          r.op = OpType::READ;
          r.region = TensorRegion::DENSE_WEIGHTS;
          r.arrival_ns = layer_start_ns + (double)p * 3.0;
          pending_layer_demand++;
          mgr.submit(r, [&](const HeteroCompletion &c) {
            if (c.complete_ns > max_mem_done_ns) max_mem_done_ns = c.complete_ns;
            if (pending_layer_demand > 0) pending_layer_demand--;
          });
        }

        // (C) Submit Demand KV-Cache Reads + New KV-Cache Writes for all active sequences
        std::vector<LayoutMapper::KvAccessSpan> kv_reads;
        for (const auto &it : batch) {
          const ActiveSeq &sq = all_seqs[it.seq_idx];
          uint64_t kv_owner_id = (it.ctx_len_before <= sq.spec.shared_prefix_tokens && sq.spec.prefix_group_id > 0)
                                     ? (uint64_t)sq.spec.prefix_group_id
                                     : (1000ull + sq.spec.req_id);
          if (it.ctx_len_before > 0) {
            uint32_t eff_kv_ctx = (m_cfg.model.attn_sparse_topk > 0)
                                      ? std::min<uint32_t>(it.ctx_len_before, m_cfg.model.attn_sparse_topk + 512u)
                                      : it.ctx_len_before;
            logical_kv_read_bytes += (uint64_t)eff_kv_ctx * kv_bpt;
            mapper.build_kv_read_requests(kv_owner_id, l, total_layers, eff_kv_ctx, kv_bpt, &kv_reads);
            // Cap ultra-long KV reads cleanly if downsampled
            size_t cap_kv = (m_cfg.max_sim_pages_per_layer > 0)
                                ? std::min<size_t>(kv_reads.size(), m_cfg.max_sim_pages_per_layer)
                                : kv_reads.size();
            double kv_scale = cap_kv > 0 ? (double)kv_reads.size() / (double)cap_kv : 1.0;
            for (size_t ki = 0; ki < cap_kv; ++ki) {
              physical_kv_read_bytes += (uint64_t)((double)pg_bytes * kv_scale);
              HeteroRequest kr;
              kr.addr = kv_reads[ki].addr;
              kr.bytes = kv_reads[ki].bytes;
              kr.op = OpType::READ;
              kr.region = TensorRegion::KV_CACHE;
              kr.arrival_ns = layer_start_ns + 200.0 + (double)ki * 5.0;
              pending_layer_demand++;
              mgr.submit(kr, [&](const HeteroCompletion &c) {
                if (c.complete_ns > max_mem_done_ns) max_mem_done_ns = c.complete_ns;
                if (pending_layer_demand > 0) pending_layer_demand--;
              });
            }
          }

          // New KV append write: posted into HBM / HBF Base-Die Write Buffer so SM FFN
          // proceeds immediately while libhbf executes real background tPROG & write-read interference!
          auto kw_span = mapper.build_kv_append_write(
              1000ull + sq.spec.req_id, l, total_layers, it.ctx_len_before, it.new_tokens, kv_bpt);
          HeteroRequest kw;
          kw.addr = kw_span.addr;
          kw.bytes = kw_span.bytes;
          kw.op = OpType::WRITE;
          kw.region = TensorRegion::KV_CACHE;
          kw.arrival_ns = layer_start_ns + 350.0;
          mgr.submit(kw);
        }

        // (D) Submit Demand MoE Expert Weight Reads
        if (m_cfg.model.is_moe) {
          double moe_start_ns = layer_start_ns + layer_compute_ns * 0.35;
          for (size_t ei = 0; ei < step_experts[l].size(); ++ei) {
            uint32_t eid = step_experts[l][ei];
            bool pinned = mapper.is_expert_pinned_in_hbm(eid, m_cfg.model.num_experts);
            for (uint32_t p = 0; p < exp_pages_sim; ++p) {
              uint64_t a = mapper.expert_weight_page_addr(l, eid, m_cfg.model.num_experts, p, exp_pages_sim);
              if (!pinned && hcfg.place_experts_in_hbf) {
                uint32_t cid = (uint32_t)((a / pg_bytes) % total_hbf_ch);
                ch_read_counts[cid]++;
                layer_ch_reads[cid]++;
              }
              // In SlipStream demand-paced mode, releasing an SSHR slot on demand consumption
              // immediately lets the Staging Warp issue the next lookahead page!
              if (m_cfg.prefetch == PrefetchStrategy::PACED_STAGING &&
                  ei + 2 < step_experts[l].size()) {
                uint32_t next_eid = step_experts[l][ei + 2];
                if (!mapper.is_expert_pinned_in_hbm(next_eid, m_cfg.model.num_experts)) {
                  uint64_t na = mapper.expert_weight_page_addr(l, next_eid, m_cfg.model.num_experts, p, exp_pages_sim);
                  mgr.issue_prefetch(na, pg_bytes, moe_start_ns + (double)(ei * exp_pages_sim + p) * 3.0);
                }
              }
              HeteroRequest er;
              er.addr = a;
              er.bytes = pg_bytes;
              er.op = OpType::READ;
              er.region = TensorRegion::EXPERT_WEIGHTS;
              er.pinned_in_hbm = pinned;
              er.arrival_ns = moe_start_ns + (double)(ei * exp_pages_sim + p) * 3.0;
              pending_layer_demand++;
              mgr.submit(er, [&](const HeteroCompletion &c) {
                if (c.complete_ns > max_mem_done_ns) max_mem_done_ns = c.complete_ns;
                if (pending_layer_demand > 0) pending_layer_demand--;
              });
            }
          }
        }

        // Step discrete events ONLY until all demand requests of layer `l` complete,
        // keeping in-flight background prefetches for layer `l+1` genuinely overlapping
        // with layer `l` execution!
        while (pending_layer_demand > 0 && mgr.step_one_event()) {
        }
        double raw_mem_span_ns = std::max(0.0, max_mem_done_ns - layer_start_ns);

        // Exact wave & bandwidth accounting when downsampling giant 70B-671B tensors:
        // When page_downsample == 1.0, extra_wave_ns == 0 (100% raw discrete-event span).
        double extra_wave_ns = 0.0;
        if (page_downsample > 1.0001) {
          uint64_t l_hits = mgr.hbm_hits_count() - hits_before;
          uint64_t l_misses = mgr.hbf_misses_count() - misses_before;
          double l_ch_imb = 1.0;
          uint64_t l_tot_ch = 0, l_max_ch = 0;
          for (uint64_t c : layer_ch_reads) {
            l_tot_ch += c;
            if (c > l_max_ch) l_max_ch = c;
          }
          if (l_tot_ch > 0) {
            l_ch_imb = (double)l_max_ch / ((double)l_tot_ch / (double)total_hbf_ch);
          }
          hbf_ucie_spec_t lspec = hbf_make_ucie_spec(
              hcfg.hbf.speed_grade, hcfg.hbf.custom_channel_bw_gbps,
              hcfg.hbf.axi_ports, hcfg.hbf.link_overhead_bytes);
          double ch_plane_bw = (double)(hcfg.hbf.banks_per_channel * hcfg.hbf.planes_per_bank) *
                               (double)pg_bytes / std::max(100.0, hcfg.hbf.t_r_ns);
          double ch_tsv_bw = (double)hcfg.hbf.tsv_buses_per_channel * hcfg.hbf.tsv_bw_gbps_per_bus;
          double eff_ch_bw = std::min({lspec.user_bw_gbps, ch_plane_bw, ch_tsv_bw});
          double total_hbf_bw_bpns = std::max(1.0, (double)total_hbf_ch * eff_ch_bw);
          double total_hbm_bw_bpns = std::max(1.0, (double)hcfg.hbm.num_stacks * hcfg.hbm.bw_gbps_per_stack);
          if (hcfg.topology == PackagingTopology::CASCADED) {
            total_hbf_bw_bpns = std::min(total_hbf_bw_bpns, std::max(1.0, hcfg.hbm.cascade_relay_bw_gbps));
          }
          double extra_hbf_bytes = (page_downsample - 1.0) * (double)l_misses * (double)pg_bytes;
          double extra_hbm_bytes = (page_downsample - 1.0) * (double)l_hits * (double)pg_bytes;
          extra_wave_ns = (extra_hbf_bytes * l_ch_imb) / total_hbf_bw_bpns +
                          extra_hbm_bytes / total_hbm_bw_bpns;
        }
        double scaled_mem_ns = raw_mem_span_ns + extra_wave_ns;

        double layer_wall_ns = 0.0;
        double exposed_stall_ns = 0.0;
        bool any_hbf_region = hcfg.place_dense_in_hbf ||
                              (m_cfg.model.is_moe && hcfg.place_experts_in_hbf) ||
                              hcfg.place_kv_in_hbf ||
                              (m_cfg.model.engram_num_layers > 0 && hcfg.place_engram_in_hbf);
        if (cal.enabled && !any_hbf_region) {
          // Calibrated full-HBM GPU baseline (used for real-GPU ground-truth validation!)
          layer_wall_ns = layer_compute_ns;
          exposed_stall_ns = 0.0;
        } else if (cal.enabled) {
          layer_wall_ns = cal_fixed_ns + std::max(cal_active_gpu_ns, scaled_mem_ns);
          exposed_stall_ns = std::max(0.0, scaled_mem_ns - cal_active_gpu_ns);
        } else {
          layer_wall_ns = std::max(layer_compute_ns, scaled_mem_ns);
          exposed_stall_ns = std::max(0.0, scaled_mem_ns - layer_compute_ns);
        }

        // Advance background HBF prefetches/swap-outs across the exact 1-layer window
        mgr.advance_to(layer_start_ns + layer_wall_ns);
        sim_clock_ns = std::max(layer_start_ns + layer_wall_ns, mgr.hbf().now_ns());

        step_compute_ns += layer_compute_ns * step_layer_scale;
        step_exposed_mem_ns += exposed_stall_ns * step_layer_scale;
        step_wall_unscaled_ns += layer_wall_ns;
      }

      double step_fixed_ns = cal.enabled ? (cal.step_fixed_overhead_us * 1e3) : 0.0;
      now_ns += step_wall_unscaled_ns * step_layer_scale + step_fixed_ns;
      sim_clock_ns = std::max(sim_clock_ns, now_ns);

      sum.total_compute_ms += (step_compute_ns + step_fixed_ns) / 1e6;
      sum.total_exposed_mem_stall_ms += step_exposed_mem_ns / 1e6;
      step_idx++;

      // Update sequence progress & retire finished requests (keep budget-deferred prefill reqs queued!)
      std::unordered_map<size_t, const StepItem *> scheduled_in_step;
      for (const auto &it : batch) scheduled_in_step[it.seq_idx] = &it;

      std::vector<size_t> next_running;
      for (size_t idx : running) {
        auto sit = scheduled_in_step.find(idx);
        if (sit == scheduled_in_step.end()) {
          next_running.push_back(idx);
          continue;
        }
        const StepItem &it = *(sit->second);
        ActiveSeq &sq = all_seqs[idx];
        if (it.is_prefill) {
          sq.prefilled_tokens += it.new_tokens;
          if (sq.prefilled_tokens >= sq.spec.prompt_tokens) {
            sq.prefill_done = true;
            sq.generated_tokens = 1;  // First output token produced at end of prefill!
            sq.first_token_ns = now_ns;
          }
        } else {
          sq.generated_tokens += 1;
        }
        if (sq.prefill_done && sq.generated_tokens >= sq.spec.output_tokens) {
          sq.finish_ns = now_ns;
          completed_cnt++;
        } else {
          next_running.push_back(idx);
        }
      }
      running = std::move(next_running);
    }

    mgr.finish();
    // 4. Aggregate Final End-to-End Serving & Memory Statistics
    sum.hetero = mgr.stats();
    sum.num_requests = (uint32_t)all_seqs.size();
    sum.scheduler_steps = step_idx;

    double first_arr_ms = all_seqs.empty() ? 0.0 : all_seqs.front().spec.arrival_ms;
    double last_fin_ms = 0.0;
    std::vector<double> ttfts, tpots;
    for (const auto &sq : all_seqs) {
      ServingRequestResult rr;
      rr.req_id = sq.spec.req_id;
      rr.arrival_ms = sq.spec.arrival_ms;
      rr.first_token_ms = sq.first_token_ns / 1e6;
      rr.finish_ms = sq.finish_ns / 1e6;
      rr.ttft_ms = std::max(0.0, rr.first_token_ms - rr.arrival_ms);
      rr.prompt_tokens = sq.spec.prompt_tokens;
      rr.output_tokens = sq.spec.output_tokens;
      if (sq.spec.output_tokens > 1) {
        rr.mean_tpot_ms = std::max(0.0, rr.finish_ms - rr.first_token_ms) /
                          (double)(sq.spec.output_tokens - 1);
      } else {
        rr.mean_tpot_ms = rr.ttft_ms;
      }
      last_fin_ms = std::max(last_fin_ms, rr.finish_ms);
      sum.total_prompt_tokens += rr.prompt_tokens;
      sum.total_output_tokens += rr.output_tokens;
      ttfts.push_back(rr.ttft_ms);
      tpots.push_back(rr.mean_tpot_ms);
      sum.per_request.push_back(rr);
    }

    sum.total_time_ms = std::max(1e-6, last_fin_ms - first_arr_ms);
    sum.output_throughput_tok_s = (double)sum.total_output_tokens / (sum.total_time_ms / 1e3);
    sum.total_throughput_tok_s =
        (double)(sum.total_prompt_tokens + sum.total_output_tokens) / (sum.total_time_ms / 1e3);

    auto pct_vec = [](std::vector<double> v, double q, double *mean_out) {
      if (v.empty()) {
        if (mean_out) *mean_out = 0.0;
        return 0.0;
      }
      std::sort(v.begin(), v.end());
      if (mean_out) {
        double s = 0.0;
        for (double x : v) s += x;
        *mean_out = s / (double)v.size();
      }
      size_t idx = (size_t)std::floor(q * (double)(v.size() - 1));
      return v[std::min(idx, v.size() - 1)];
    };

    sum.p50_ttft_ms = pct_vec(ttfts, 0.50, &sum.mean_ttft_ms);
    sum.p99_ttft_ms = pct_vec(ttfts, 0.99, nullptr);
    sum.p50_tpot_ms = pct_vec(tpots, 0.50, &sum.mean_tpot_ms);
    sum.p99_tpot_ms = pct_vec(tpots, 0.99, nullptr);

    if (expert_layer_samples > 0) {
      sum.avg_active_experts_per_layer = (double)sum_active_experts / (double)expert_layer_samples;
    }

    uint64_t tot_ch_reads = 0, max_ch_reads = 0;
    for (uint64_t c : ch_read_counts) {
      tot_ch_reads += c;
      if (c > max_ch_reads) max_ch_reads = c;
    }
    if (tot_ch_reads > 0 && !ch_read_counts.empty()) {
      double mean_ch = (double)tot_ch_reads / (double)ch_read_counts.size();
      sum.channel_load_imbalance_ratio = mean_ch > 0.0 ? (double)max_ch_reads / mean_ch : 1.0;
    }
    if (logical_kv_read_bytes > 0 && physical_kv_read_bytes > 0) {
      sum.kv_read_amplification =
          std::max(1.0, (double)physical_kv_read_bytes / (double)logical_kv_read_bytes);
    }

    double gpu_compute_j = (sum.total_time_ms / 1e3) * m_cfg.gpu.active_gpu_power_w;
    double mem_j = (sum.hetero.hbm_energy_j + sum.hetero.hbf.total_energy_j) *
                   page_downsample * layer_scale;
    sum.total_energy_j = gpu_compute_j + mem_j;
    sum.energy_j_per_output_token =
        sum.total_output_tokens > 0 ? sum.total_energy_j / (double)sum.total_output_tokens : 0.0;

    return sum;
  }

 private:
  ServingSimConfig m_cfg;
};

// ============================================================================
// 6. Direct Memory Trace Replay Engine (CSV & Extracted .traceg Memory Streams)
// ============================================================================
struct TraceReplayConfig {
  std::string trace_csv_path;
  HeteroConfig hetero;
  LayoutConfig layout;
  uint32_t num_hbf_stacks = 1;
  double clock_mhz = 1000.0;               // Converts `sim_cycle` to ns when replaying cycle CSVs
  uint32_t trace_prefetch_window = 0;      // >0 prefetches N upcoming unique 4 KiB pages ahead
  double trace_prefetch_lead_ns = 15000.0; // Lead time (ns) when trace_prefetch_window > 0
  uint64_t max_requests = 0;               // 0 = replay entire file
};

struct TraceReplaySummary {
  uint64_t total_records = 0;
  uint64_t read_records = 0;
  uint64_t write_records = 0;
  double wall_clock_ms = 0.0;
  double sim_rate_kreqs_s = 0.0;
  double channel_load_imbalance_ratio = 1.0;
  HeteroStats hetero;
};

inline uint64_t parse_u64_auto(const std::string &s) {
  std::string t = trim_ws(s);
  if (t.empty()) return 0;
  return std::stoull(t, nullptr, 0);
}

inline bool run_memory_trace_replay(const TraceReplayConfig &cfg,
                                    TraceReplaySummary *out,
                                    std::string *err) {
  std::ifstream f(cfg.trace_csv_path);
  if (!f.is_open()) {
    if (err) *err = "cannot open memory trace CSV: " + cfg.trace_csv_path;
    return false;
  }

  struct RawRec {
    double ts_ns;
    OpType op;
    uint64_t addr;
    uint32_t bytes;
    TensorRegion reg;
  };
  std::vector<RawRec> recs;
  std::string line;
  std::unordered_map<std::string, size_t> col_idx;
  bool has_header = false;
  double ns_per_cycle = 1000.0 / std::max(1.0, cfg.clock_mhz);

  while (std::getline(f, line)) {
    std::string t = trim_ws(line);
    if (t.empty() || t[0] == '#') continue;
    auto cols = split_char(t, ',');
    if (cols.empty()) continue;

    if (!has_header && recs.empty() && !std::isdigit((unsigned char)cols[0][0])) {
      for (size_t i = 0; i < cols.size(); ++i) col_idx[to_lower_str(cols[i])] = i;
      has_header = true;
      continue;
    }

    RawRec r = {0.0, OpType::READ, 0, 64, TensorRegion::EXPERT_WEIGHTS};
    if (has_header) {
      if (col_idx.count("timestamp_ns")) {
        r.ts_ns = std::stod(cols[col_idx["timestamp_ns"]]);
      } else if (col_idx.count("sim_cycle")) {
        r.ts_ns = std::stod(cols[col_idx["sim_cycle"]]) * ns_per_cycle;
      } else if (col_idx.count("cycle")) {
        r.ts_ns = std::stod(cols[col_idx["cycle"]]) * ns_per_cycle;
      }

      // Skip lifecycle diagnostic rows other than ingress/admit if replaying hbf_trace CSV
      if (col_idx.count("state")) {
        std::string st = to_lower_str(cols[col_idx["state"]]);
        if (!st.empty() && st != "admit" && st != "enqueue" && st != "arrival" && st != "ingress")
          continue;
      }

      std::string op_s = col_idx.count("op") ? to_lower_str(cols[col_idx["op"]]) : "r";
      r.op = (op_s == "w" || op_s == "write" || op_s.rfind("st", 0) == 0) ? OpType::WRITE : OpType::READ;

      if (col_idx.count("addr")) r.addr = parse_u64_auto(cols[col_idx["addr"]]);
      else if (col_idx.count("address")) r.addr = parse_u64_auto(cols[col_idx["address"]]);

      if (col_idx.count("bytes") && !cols[col_idx["bytes"]].empty()) {
        r.bytes = std::max<uint32_t>(64u, (uint32_t)parse_u64_auto(cols[col_idx["bytes"]]));
      }
      if (col_idx.count("region")) {
        std::string rg = to_lower_str(cols[col_idx["region"]]);
        if (rg == "kv" || rg == "kv_cache") r.reg = TensorRegion::KV_CACHE;
        else if (rg == "dense" || rg == "dense_weights") r.reg = TensorRegion::DENSE_WEIGHTS;
        else if (rg == "act" || rg == "activation") r.reg = TensorRegion::ACTIVATION;
      }
    } else {
      // Headerless fallback: timestamp_ns,op,addr[,bytes[,region]]
      if (cols.size() < 3) continue;
      r.ts_ns = std::stod(cols[0]);
      std::string op_s = to_lower_str(cols[1]);
      r.op = (op_s == "w" || op_s == "write" || op_s.rfind("st", 0) == 0) ? OpType::WRITE : OpType::READ;
      r.addr = parse_u64_auto(cols[2]);
      if (cols.size() >= 4 && !cols[3].empty())
        r.bytes = std::max<uint32_t>(64u, (uint32_t)parse_u64_auto(cols[3]));
      if (cols.size() >= 5) {
        std::string rg = to_lower_str(cols[4]);
        if (rg == "kv" || rg == "kv_cache") r.reg = TensorRegion::KV_CACHE;
        else if (rg == "dense") r.reg = TensorRegion::DENSE_WEIGHTS;
      }
    }
    r.bytes = std::min<uint32_t>(4096u, r.bytes);
    recs.push_back(r);
    if (cfg.max_requests > 0 && recs.size() >= cfg.max_requests) break;
  }

  if (recs.empty()) {
    if (err) *err = "no valid memory trace records found in " + cfg.trace_csv_path;
    return false;
  }
  std::stable_sort(recs.begin(), recs.end(), [](const RawRec &a, const RawRec &b) {
    return a.ts_ns < b.ts_ns;
  });

  HeteroConfig hcfg = cfg.hetero;
  uint32_t ch_per_stack = (hcfg.hbf.speed_grade == 1) ? 8u : 16u;
  uint32_t total_ch = std::max(1u, cfg.num_hbf_stacks) * ch_per_stack;
  hcfg.hbf.num_channels = total_ch;
  hcfg.hbf.max_active_planes_total = std::max(1u, cfg.num_hbf_stacks) * 2048u;
  hcfg.hbf.channel_map_mode = 0;

  LayoutConfig lcfg = cfg.layout;
  lcfg.num_channels = total_ch;
  LayoutMapper mapper(lcfg);
  HeteroMemMgr mgr(hcfg);

  std::vector<uint64_t> ch_reads(total_ch, 0);
  uint32_t pg = std::max(4096u, hcfg.hbf.page_bytes);

  // Remap addresses up-front so optional trace lookahead sees final physical pages
  std::vector<uint64_t> mapped_addrs(recs.size());
  for (size_t i = 0; i < recs.size(); ++i) {
    mapped_addrs[i] = mapper.remap_raw_trace_addr(recs[i].addr);
  }

  std::unordered_set<uint64_t> demand_seen_pages;
  std::unordered_set<uint64_t> seen_or_prefetched;
  size_t pf_cursor = 0;

  for (size_t i = 0; i < recs.size(); ++i) {
    mgr.advance_to(recs[i].ts_ns);
    uint64_t cur_page = mapped_addrs[i] / pg;
    if (recs[i].op == OpType::READ) {
      demand_seen_pages.insert(cur_page);
      seen_or_prefetched.insert(cur_page);
    }

    // Sliding-window trace lookahead prefetcher: maintains up to `trace_prefetch_window`
    // unique upcoming 4 KiB read pages staged/in-flight ahead of current demand `i`.
    if (cfg.trace_prefetch_window > 0 &&
        (hcfg.paradigm == AccessParadigm::ASYNC_PREFETCH ||
         hcfg.paradigm == AccessParadigm::BASE_DIE_STAGING)) {
      if (pf_cursor <= i) pf_cursor = i + 1;
      while (pf_cursor < recs.size() &&
             (seen_or_prefetched.size() - demand_seen_pages.size()) < cfg.trace_prefetch_window) {
        if (recs[pf_cursor].op == OpType::READ) {
          uint64_t pblk = mapped_addrs[pf_cursor] / pg;
          if (seen_or_prefetched.insert(pblk).second) {
            mgr.issue_prefetch(pblk * pg, pg, recs[i].ts_ns);
          }
        }
        pf_cursor++;
      }
    }

    HeteroRequest hr;
    hr.addr = mapped_addrs[i];
    hr.bytes = recs[i].bytes;
    hr.op = recs[i].op;
    hr.region = recs[i].reg;
    hr.arrival_ns = recs[i].ts_ns;
    if (hr.op == OpType::READ) {
      out->read_records++;
      ch_reads[(hr.addr / pg) % total_ch]++;
    } else {
      out->write_records++;
    }
    mgr.submit(hr);
  }
  mgr.finish();

  out->total_records = recs.size();
  out->hetero = mgr.stats();
  uint64_t tot_c = 0, max_c = 0;
  for (uint64_t c : ch_reads) {
    tot_c += c;
    if (c > max_c) max_c = c;
  }
  if (tot_c > 0 && !ch_reads.empty()) {
    out->channel_load_imbalance_ratio = (double)max_c / ((double)tot_c / (double)ch_reads.size());
  }
  return true;
}

}  // namespace libhbf

#endif  // HBF_LLM_SERVING_H
