// HBF v0.8.0: Tensor & KV-Cache Physical Data Layout Mapper (hbf_layout.h)
//
// Translates logical LLM tensor accesses (Dense weights, MoE experts, KV cache
// blocks, and raw trace addresses) into physical HBM/HBF byte addresses that
// exercise real channel/plane/zone concurrency and sub-page read amplification
// inside libhbf::HbfDevice and HeteroMemMgr.
//
// Supported Data Layout Policies:
//   1. PAGE_STRIPE          : 4 KiB pages striped round-robin across all HBF channels.
//   2. CHANNEL_PARTITION    : Contiguous per-channel address partitions (OCP §13.3.3).
//   3. EXPERT_STRIPED       : Each MoE expert striped across all HBF channels.
//   4. EXPERT_CHANNEL_BOUND : Each MoE expert bound to a single HBF channel
//                             (exposes multi-expert channel collision & imbalance).
//   5. KV_LAYER_MAJOR       : Per-(sequence, layer) contiguous 4 KiB KV blocks
//                             striped across channels (1.0x read amplification).
//   6. KV_TOKEN_INTERLEAVED : Naive time-ordered append log interleaving all layers
//                             per token (scatters 1 layer's KV across many 4 KiB pages).

#ifndef HBF_LAYOUT_H
#define HBF_LAYOUT_H

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace libhbf {

enum class DataLayoutPolicy : uint8_t {
  PAGE_STRIPE = 0,
  CHANNEL_PARTITION = 1,
  EXPERT_STRIPED = 2,
  EXPERT_CHANNEL_BOUND = 3,
  KV_LAYER_MAJOR = 4,
  KV_TOKEN_INTERLEAVED = 5
};

inline const char *layout_policy_name(DataLayoutPolicy p) {
  switch (p) {
    case DataLayoutPolicy::PAGE_STRIPE:          return "page_stripe";
    case DataLayoutPolicy::CHANNEL_PARTITION:    return "channel_partition";
    case DataLayoutPolicy::EXPERT_STRIPED:       return "expert_striped";
    case DataLayoutPolicy::EXPERT_CHANNEL_BOUND: return "expert_channel_bound";
    case DataLayoutPolicy::KV_LAYER_MAJOR:       return "kv_layer_major";
    case DataLayoutPolicy::KV_TOKEN_INTERLEAVED: return "kv_token_interleaved";
  }
  return "page_stripe";
}

inline bool parse_layout_policy(const std::string &s, DataLayoutPolicy *out) {
  if (s == "page_stripe" || s == "stripe") {
    *out = DataLayoutPolicy::PAGE_STRIPE; return true;
  }
  if (s == "channel_partition" || s == "partition") {
    *out = DataLayoutPolicy::CHANNEL_PARTITION; return true;
  }
  if (s == "expert_striped") {
    *out = DataLayoutPolicy::EXPERT_STRIPED; return true;
  }
  if (s == "expert_channel_bound" || s == "expert_bound") {
    *out = DataLayoutPolicy::EXPERT_CHANNEL_BOUND; return true;
  }
  if (s == "kv_layer_major" || s == "layer_major") {
    *out = DataLayoutPolicy::KV_LAYER_MAJOR; return true;
  }
  if (s == "kv_token_interleaved" || s == "token_interleaved" || s == "kv_log") {
    *out = DataLayoutPolicy::KV_TOKEN_INTERLEAVED; return true;
  }
  return false;
}

struct LayoutConfig {
  DataLayoutPolicy policy = DataLayoutPolicy::PAGE_STRIPE;
  uint32_t num_channels = 16;
  uint32_t page_bytes = 4096;
  uint64_t pages_per_channel = 8388608ull;  // 32 GiB / 4 KiB
  double hot_expert_pin_ratio = 0.0;        // Top fraction [0..1] of experts pinned in HBM
};

// Address regions (non-overlapping 48-bit logical base offsets)
static constexpr uint64_t HBF_ADDR_DENSE_BASE  = 0x000000000000ull;  // 0 .. 256 GiB
static constexpr uint64_t HBF_ADDR_EXPERT_BASE = 0x004000000000ull;  // 256 GiB .. 4 TiB
static constexpr uint64_t HBF_ADDR_KV_BASE     = 0x040000000000ull;  // 4 TiB .. 16 TiB
static constexpr uint64_t HBF_ADDR_ENGRAM_BASE = 0x100000000000ull;  // 16 TiB .. 32 TiB (N-gram Engram tables)

class LayoutMapper {
 public:
  explicit LayoutMapper(const LayoutConfig &cfg = LayoutConfig()) : m_cfg(cfg) {}

  void configure(const LayoutConfig &cfg) { m_cfg = cfg; }
  const LayoutConfig &config() const { return m_cfg; }

  // Whether an expert index (0 = hottest in rank order, num_experts-1 = coldest)
  // is statically pinned in HBM under hot-expert pinning.
  bool is_expert_pinned_in_hbm(uint32_t expert_id, uint32_t num_experts) const {
    if (m_cfg.hot_expert_pin_ratio <= 0.0 || num_experts == 0) return false;
    uint32_t pinned_cnt = (uint32_t)std::floor(m_cfg.hot_expert_pin_ratio * (double)num_experts);
    return expert_id < pinned_cnt;
  }

  // Construct a byte address that lands on an exact target channel & local page
  // under libhbf's default page-interleaved mapping (gpage % nch == target_ch).
  uint64_t compose_channel_page_addr(uint64_t region_base,
                                     uint32_t target_ch,
                                     uint64_t local_page_idx,
                                     uint32_t in_page_offset = 0) const {
    uint32_t nch = std::max(1u, m_cfg.num_channels);
    uint32_t pg = std::max(4096u, m_cfg.page_bytes);
    uint64_t base_gpage = region_base / pg;
    // Align base_gpage to a multiple of nch so (base_gpage + local_page*nch + ch) % nch == ch
    uint64_t aligned_base = (base_gpage / nch) * nch;
    uint64_t gpage = aligned_base + local_page_idx * (uint64_t)nch + (target_ch % nch);
    return gpage * (uint64_t)pg + (in_page_offset % pg);
  }

  // Map a 4 KiB page of dense weights for (layer_id, page_in_layer, pages_per_layer).
  // Map a deterministic N-gram Engram hash bucket to a 4 KiB page across HBF channels.
  uint64_t engram_lookup_page_addr(uint32_t layer_id, uint64_t hash_bucket_id) const {
    uint32_t nch = std::max(1u, m_cfg.num_channels);
    uint64_t mix = (hash_bucket_id * 11400714819323198485ull) ^ ((uint64_t)layer_id * 0x9e3779b97f4a7c15ull);
    uint32_t ch = (m_cfg.policy == DataLayoutPolicy::CHANNEL_PARTITION)
                      ? (uint32_t)(layer_id % nch)
                      : (uint32_t)(mix % nch);
    uint64_t local_pg = (mix / nch) % std::max<uint64_t>(1ull, m_cfg.pages_per_channel / 4ull);
    return compose_channel_page_addr(HBF_ADDR_ENGRAM_BASE, ch, local_pg, 0);
  }

  uint64_t dense_weight_page_addr(uint32_t layer_id,
                                  uint32_t page_in_layer,
                                  uint32_t pages_per_layer) const {
    uint32_t nch = std::max(1u, m_cfg.num_channels);
    uint64_t linear_pg = (uint64_t)layer_id * std::max(1u, pages_per_layer) + page_in_layer;
    if (m_cfg.policy == DataLayoutPolicy::CHANNEL_PARTITION) {
      // Group contiguous layers onto single channels sequentially
      uint32_t ch = (layer_id) % nch;
      uint64_t local_pg = ((uint64_t)(layer_id / nch) * std::max(1u, pages_per_layer)) + page_in_layer;
      return compose_channel_page_addr(HBF_ADDR_DENSE_BASE, ch, local_pg);
    }
    uint32_t ch = (uint32_t)(linear_pg % nch);
    uint64_t local_pg = linear_pg / nch;
    return compose_channel_page_addr(HBF_ADDR_DENSE_BASE, ch, local_pg);
  }

  // Map a 4 KiB page of MoE expert weights for (layer_id, expert_id, page_in_expert).
  uint64_t expert_weight_page_addr(uint32_t layer_id,
                                   uint32_t expert_id,
                                   uint32_t num_experts,
                                   uint32_t page_in_expert,
                                   uint32_t pages_per_expert) const {
    uint32_t nch = std::max(1u, m_cfg.num_channels);
    uint64_t ppe = std::max(1u, pages_per_expert);
    uint64_t ne = std::max(1u, num_experts);

    if (m_cfg.policy == DataLayoutPolicy::EXPERT_CHANNEL_BOUND ||
        m_cfg.policy == DataLayoutPolicy::CHANNEL_PARTITION) {
      // Entire expert resides on ONE channel: multiple active experts colliding on the
      // same channel serialize on that channel's planes, TSV, and UCIe RX link!
      uint32_t ch = (uint32_t)(((uint64_t)layer_id * 131ull + expert_id) % nch);
      uint64_t slot_on_ch = ((uint64_t)layer_id * ne + expert_id) / nch;
      uint64_t local_pg = slot_on_ch * ppe + page_in_expert;
      return compose_channel_page_addr(HBF_ADDR_EXPERT_BASE, ch, local_pg);
    }

    // Default (PAGE_STRIPE / EXPERT_STRIPED / KV_*): stripe every expert's pages across ALL channels
    uint64_t global_exp_idx = (uint64_t)layer_id * ne + expert_id;
    uint64_t linear_pg = global_exp_idx * ppe + page_in_expert;
    uint32_t ch = (uint32_t)(linear_pg % nch);
    uint64_t local_pg = linear_pg / nch;
    return compose_channel_page_addr(HBF_ADDR_EXPERT_BASE, ch, local_pg);
  }

  // Generate KV-cache read pages & bytes for one (seq_id, layer_id) over `seq_len_tokens`
  // given `kv_bytes_per_token_per_layer` and total `num_layers`.
  // Populates `(addr, req_bytes)` pairs representing the physical requests emitted.
  struct KvAccessSpan {
    uint64_t addr;
    uint32_t bytes;
  };

  void build_kv_read_requests(uint64_t seq_id,
                              uint32_t layer_id,
                              uint32_t num_layers,
                              uint32_t seq_len_tokens,
                              uint32_t kv_bytes_per_tok_layer,
                              std::vector<KvAccessSpan> *out_reqs) const {
    out_reqs->clear();
    if (seq_len_tokens == 0 || kv_bytes_per_tok_layer == 0) return;
    uint32_t pg = std::max(4096u, m_cfg.page_bytes);
    uint32_t nch = std::max(1u, m_cfg.num_channels);

    if (m_cfg.policy == DataLayoutPolicy::KV_TOKEN_INTERLEAVED) {
      // Naive token-append log: at each token step t, all `num_layers` write their
      // `kv_bytes_per_tok_layer` adjacently into a shared sequential log per sequence.
      // Step stride = num_layers * kv_bytes_per_tok_layer.
      // When layer `layer_id` reads its past `seq_len_tokens` KV entries, consecutive
      // tokens for `layer_id` sit `step_stride` bytes apart — touching distinct 4 KiB pages!
      uint64_t step_stride = (uint64_t)std::max(1u, num_layers) * kv_bytes_per_tok_layer;
      uint64_t seq_region_pages = 262144ull;  // 1 GiB virtual log window per sequence
      uint64_t last_gpage = ~0ull;
      uint32_t acc_bytes = 0;
      uint32_t req_unit = std::min<uint32_t>(pg, std::max<uint32_t>(64u, kv_bytes_per_tok_layer));

      for (uint32_t t = 0; t < seq_len_tokens; ++t) {
        uint64_t byte_off = (uint64_t)t * step_stride + (uint64_t)layer_id * kv_bytes_per_tok_layer;
        uint64_t log_page = byte_off / pg;
        uint64_t gpage_idx = seq_id * seq_region_pages + log_page;
        if (gpage_idx == last_gpage && acc_bytes + req_unit <= pg) {
          acc_bytes += req_unit;
        } else {
          if (last_gpage != ~0ull) {
            uint32_t ch = (uint32_t)(last_gpage % nch);
            uint64_t lpg = last_gpage / nch;
            out_reqs->push_back({compose_channel_page_addr(HBF_ADDR_KV_BASE, ch, lpg), acc_bytes});
          }
          last_gpage = gpage_idx;
          acc_bytes = req_unit;
        }
      }
      if (last_gpage != ~0ull) {
        uint32_t ch = (uint32_t)(last_gpage % nch);
        uint64_t lpg = last_gpage / nch;
        out_reqs->push_back({compose_channel_page_addr(HBF_ADDR_KV_BASE, ch, lpg), acc_bytes});
      }
      return;
    }

    // Default Layer-Major Paged KV layout (vLLM PagedAttention block layout):
    // Each (seq_id, layer_id) packs tokens contiguously into 4 KiB KV blocks striped across channels.
    uint64_t total_kv_bytes = (uint64_t)seq_len_tokens * kv_bytes_per_tok_layer;
    uint64_t full_pages = (total_kv_bytes + pg - 1) / pg;
    uint64_t max_blocks_per_layer = 32768ull;  // up to 128 MiB KV/layer/seq
    uint64_t base_block = (seq_id * std::max(1u, num_layers) + layer_id) * max_blocks_per_layer;

    for (uint64_t b = 0; b < full_pages; ++b) {
      uint64_t rem = total_kv_bytes - b * pg;
      uint32_t req_b = (uint32_t)std::min<uint64_t>(pg, std::max<uint64_t>(64ull, ((rem + 63) / 64) * 64));
      uint64_t linear_blk = base_block + b;
      uint32_t ch = (m_cfg.policy == DataLayoutPolicy::CHANNEL_PARTITION)
                        ? (uint32_t)((seq_id + layer_id) % nch)
                        : (uint32_t)(linear_blk % nch);
      uint64_t lpg = (m_cfg.policy == DataLayoutPolicy::CHANNEL_PARTITION)
                         ? ((seq_id / nch) * max_blocks_per_layer + b)
                         : (linear_blk / nch);
      out_reqs->push_back({compose_channel_page_addr(HBF_ADDR_KV_BASE, ch, lpg), req_b});
    }
  }

  // Address of the active KV block written at token position `token_pos` for `(seq_id, layer_id)`.
  KvAccessSpan build_kv_append_write(uint64_t seq_id,
                                     uint32_t layer_id,
                                     uint32_t num_layers,
                                     uint32_t token_pos,
                                     uint32_t new_tokens,
                                     uint32_t kv_bytes_per_tok_layer) const {
    uint32_t pg = std::max(4096u, m_cfg.page_bytes);
    uint32_t nch = std::max(1u, m_cfg.num_channels);
    uint64_t raw_bytes = (uint64_t)std::max(1u, new_tokens) * kv_bytes_per_tok_layer;
    uint32_t req_b = (uint32_t)std::min<uint64_t>(pg, std::max<uint64_t>(64ull, ((raw_bytes + 63) / 64) * 64));

    if (m_cfg.policy == DataLayoutPolicy::KV_TOKEN_INTERLEAVED) {
      uint64_t step_stride = (uint64_t)std::max(1u, num_layers) * kv_bytes_per_tok_layer;
      uint64_t byte_off = (uint64_t)token_pos * step_stride + (uint64_t)layer_id * kv_bytes_per_tok_layer;
      uint64_t log_page = byte_off / pg;
      uint32_t in_off = (uint32_t)((byte_off % pg) & ~63ull);
      uint64_t gpage_idx = seq_id * 262144ull + log_page;
      uint32_t ch = (uint32_t)(gpage_idx % nch);
      uint64_t lpg = gpage_idx / nch;
      return {compose_channel_page_addr(HBF_ADDR_KV_BASE, ch, lpg, in_off), req_b};
    }

    uint64_t max_blocks_per_layer = 32768ull;
    uint64_t byte_off = (uint64_t)token_pos * kv_bytes_per_tok_layer;
    uint64_t blk_idx = byte_off / pg;
    uint32_t in_off = (uint32_t)((byte_off % pg) & ~63ull);
    uint64_t linear_blk = (seq_id * std::max(1u, num_layers) + layer_id) * max_blocks_per_layer + blk_idx;
    uint32_t ch = (m_cfg.policy == DataLayoutPolicy::CHANNEL_PARTITION)
                      ? (uint32_t)((seq_id + layer_id) % nch)
                      : (uint32_t)(linear_blk % nch);
    uint64_t lpg = (m_cfg.policy == DataLayoutPolicy::CHANNEL_PARTITION)
                       ? ((seq_id / nch) * max_blocks_per_layer + blk_idx)
                       : (linear_blk / nch);
    return {compose_channel_page_addr(HBF_ADDR_KV_BASE, ch, lpg, in_off), req_b};
  }

  // Remap an arbitrary raw trace address according to `PAGE_STRIPE` vs `CHANNEL_PARTITION`.
  uint64_t remap_raw_trace_addr(uint64_t raw_addr, uint64_t partition_span_bytes = 268435456ull) const {
    uint32_t nch = std::max(1u, m_cfg.num_channels);
    uint32_t pg = std::max(4096u, m_cfg.page_bytes);
    uint64_t raw_pg = raw_addr / pg;
    uint32_t off = (uint32_t)(raw_addr % pg);
    if (m_cfg.policy == DataLayoutPolicy::CHANNEL_PARTITION ||
        m_cfg.policy == DataLayoutPolicy::EXPERT_CHANNEL_BOUND) {
      uint64_t span_pgs = std::max<uint64_t>(1ull, partition_span_bytes / pg);
      uint32_t ch = (uint32_t)((raw_pg / span_pgs) % nch);
      uint64_t lpg = (raw_pg / (span_pgs * nch)) * span_pgs + (raw_pg % span_pgs);
      return compose_channel_page_addr(0, ch, lpg, off);
    }
    return raw_addr;
  }

 private:
  LayoutConfig m_cfg;
};

}  // namespace libhbf

#endif  // HBF_LAYOUT_H
