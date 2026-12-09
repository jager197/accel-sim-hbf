// HBF Flash Translation Layer
//
// media_mode 0 (HBF, default): OCP HBF v0.7.0 zone-level mapping, no page
//   table, no GC.  media_mode 1 (SSD): legacy page-level FTL + GREEDY GC,
//   kept as a comparison baseline.
//
// Handles:
//   1. Logical page → physical (subarray, block, page) mapping
//   2. Block allocation for new writes
//   3. Garbage Collection: GREEDY victim selection
//
// Simplified vs. MQSim: no cached mapping table, no suspend/resume,
// no complex wear-leveling. Designed to demonstrate NAND behavior
// (erase-before-write, GC stalls) without MQSim's complexity.

#ifndef HBF_FTL_H
#define HBF_FTL_H

#include <map>
#include <set>
#include <vector>
#include <stdio.h>

class memory_config;

// Physical NAND address: (subarray, block, page)
struct hbf_phys_addr_t {
  unsigned subarray;
  unsigned block;
  unsigned page;

  hbf_phys_addr_t() : subarray(0), block(0), page(0) {}
  hbf_phys_addr_t(unsigned sa, unsigned blk, unsigned pg)
      : subarray(sa), block(blk), page(pg) {}

  bool valid() const { return subarray != ~0u && block != ~0u && page != ~0u; }
};

// Capacity usage summary, computed by hbf_ftl_t::get_usage().
// Lets the simulator report "what fraction of HBF is occupied" — useful for
// sizing weight / KV-cache regions in a paper workload.
struct hbf_usage_info_t {
  unsigned long long configured_pages; // logical cube address span
  unsigned long long allocated_pages;  // pages in allocated physical blocks
  unsigned long long total_pages;   // physical pages across all allocated blocks
  unsigned long long valid_pages;   // pages currently holding live data
  unsigned long long free_pages;    // free pages within allocated blocks
  unsigned long long total_blocks;  // blocks ever created (allocated)
  unsigned long long free_blocks;   // erased blocks waiting in the free pool
  unsigned long long logical_pages; // live logical page mappings
  unsigned subarrays_used;          // subarrays holding at least one valid page
  unsigned subarrays_total;         // total subarrays in the array
  // Utilization histogram over subarrays (fraction of pages occupied):
  // bucket 0: 0%, bucket 1: (0,25%], bucket 2: (25,50%],
  // bucket 3: (50,75%], bucket 4: (75,100%]
  unsigned histogram[5];
};

class hbf_ftl_t {
 public:
  hbf_ftl_t(const memory_config *config);

  // Translate logical page → physical address.
  // On write: allocate a new physical page if needed.
  // On read:  return existing mapping (asserts it exists).
  hbf_phys_addr_t translate(unsigned long long logical_page, bool is_write);

  // Mark a logical page as no longer valid (data overwritten)
  void invalidate(unsigned long long logical_page);

  // Media management mode (v0.4, OCP §11.4):
  //   mode 0 (hbf): NO garbage collection, NO device-side valid-data
  //     movement. A block whose valid pages all become invalid returns to
  //     the free pool immediately (it is erased on reuse). Wear leveling
  //     exists only as host-controlled zone remapping (accounted here).
  //   mode 1 (ssd): classic GREEDY GC with page relocation (comparison
  //     baseline for quantifying how SSD-derived models mispredict HBF).
  unsigned media_mode() const { return m_media_mode; }
  bool capacity_error() const { return m_capacity_error; }
  bool mapping_error() const { return m_mapping_error; }
  // Garbage Collection: pick victim block, remap valid pages, erase
  // (SSD mode only; no-op in HBF mode).
  void gc();

  // Check if GC is needed (always false in HBF mode)
  bool needs_gc() const;

  // Per-cycle: drive GC state machine (called from controller)
  void cycle();

  // Host-controlled zone remapping accounting (HBF mode, OCP §11.4.1):
  // when the PEC spread across zones exceeds the configured threshold, a
  // remap event is counted (hot zone swapped with cold zone; no device-side
  // data movement — the model has no per-zone data to move).
  void maybe_zone_remap();

  // Whether GC is currently active (victim subarray is occupied)
  bool is_in_gc() const { return m_gc_active; }

  // Compute capacity usage summary (blocks, pages, subarray spread)
  hbf_usage_info_t get_usage() const;

  // Block erase state tracking (for erase-before-write)
  bool is_block_erased(unsigned subarray, unsigned block) const;
  void mark_block_erasing(unsigned subarray, unsigned block);
  void mark_block_erased(unsigned subarray, unsigned block);

  // ── OCP HBF v0.7.0 zone-level mapping (media_mode 0, §4.6 / §11.4.1) ──
  // In HBF mode the device keeps NO 4 KiB page-level L2P table.  A Base-Die
  // SRAM table maps each channel's logical zone to a physical zone; the page
  // position inside a zone is derived arithmetically (bank/subarray stripe,
  // then block, then page), so reads/writes stay 4 KiB-granular.
  bool is_zone_mapped() const { return m_media_mode == 0; }
  // Swap two logical zones' physical zones (host-driven wear leveling).  No
  // data moves; both zones must hold no live pages (host invalidated them).
  bool swap_zones(unsigned channel, unsigned hot_logical_zone,
                  unsigned cold_logical_zone);
  // Invalidate every live page of one logical zone (host-side preparation).
  void invalidate_zone(unsigned channel, unsigned logical_zone);
  unsigned resolve_physical_zone(unsigned channel,
                                 unsigned logical_zone) const;
  unsigned long long zone_count(unsigned channel) const;
  unsigned long long pages_per_zone(unsigned channel) const;
  unsigned long long physical_zone_pec(unsigned channel,
                                       unsigned physical_zone) const;
  // Base-Die SRAM footprint of the zone table (4 B per zone entry).
  unsigned long long zone_mapping_sram_bytes() const;
  unsigned long long page_mapping_entries() const { return m_mapping.size(); }
  unsigned long long write_order_errors() const { return n_write_order_errors; }

  // Statistics
  void print_stat(FILE *fp) const;

 private:
  const memory_config *m_config;

  struct channel_zone_state_t {
    unsigned first_subarray;
    unsigned num_subarrays;
    unsigned long long channel_total_pages;
    unsigned long long pages_per_zone;
    unsigned long long num_zones;
    std::vector<unsigned> logical_to_phys_zone;  // Base-Die SRAM table
    std::vector<unsigned long long> phys_zone_pec;
    std::vector<unsigned long long> phys_zone_valid_pages;
  };
  struct zone_loc_t {
    unsigned channel;
    unsigned logical_zone;
    unsigned phys_zone;
    unsigned subarray;
    unsigned block;
    unsigned page;
    unsigned long long channel_local_page;
  };
  std::vector<channel_zone_state_t> m_channel_zones;
  unsigned long long n_write_order_errors;
  unsigned long long n_zone_live_pages;
  bool zone_locate(unsigned long long logical_page, bool is_write,
                   zone_loc_t *loc);
  hbf_phys_addr_t translate_zone(unsigned long long logical_page,
                                 bool is_write);
  void invalidate_zone_page(unsigned long long logical_page);
  unsigned channel_of_subarray(unsigned subarray) const;

  // logical page → physical address
  std::map<unsigned long long, hbf_phys_addr_t> m_mapping;

  // Physical block identifier
  struct block_key_t {
    unsigned subarray;
    unsigned block;
    bool operator<(const block_key_t &o) const {
      return subarray < o.subarray ||
             (subarray == o.subarray && block < o.block);
    }
  };

  // Reverse index: physical (subarray, block) → set of logical pages
  // Maintained in translate() and invalidate(); used by gc() to find
  // valid pages that need remapping in the victim block.
  std::map<block_key_t, std::set<unsigned long long>> m_reverse_map;

  struct block_info_t {
    unsigned total_pages;
    unsigned valid_pages;
    unsigned free_pages;
    unsigned next_free_page;  // next page to allocate in this block
    bool erased;
    unsigned long long erase_count;  // physical erase cycles (for wear leveling)
    // Zone-mapped (HBF) mode only: per-page validity inside the block.
    std::vector<unsigned char> page_valid;
  };
  std::map<block_key_t, block_info_t> m_blocks;

  // Reclaimable block pool. block_info_t::erased distinguishes SSD-GC blocks
  // that are ready to program from dirty HBF-invalidated blocks.
  std::set<block_key_t> m_free_blocks;

  // Each subarray allocates independently. A single cube-wide active block
  // can violate channel affinity as soon as writes target another subarray.
  std::map<unsigned, block_key_t> m_active_blocks;

  bool is_active_block(const block_key_t &block) const;
  void deactivate_block(const block_key_t &block);

  // Find or allocate a block for a new write
  block_key_t allocate_block(unsigned preferred_subarray);

  // Allocate a single page for GC relocation (no recursive GC trigger)
  hbf_phys_addr_t allocate_page_for_gc(unsigned long long logical_page);

  // GC state machine
  bool m_gc_active;                       // true during GC copy phase
  unsigned long long m_gc_cycles_remaining; // remaining GC latency cycles
  unsigned m_gc_victim_subarray;          // subarray occupied by GC

  // Next block ID counter
  unsigned m_next_block_id;

  // ── Capacity enforcement (v0.4) ──────────────────────────────────────
  // The modeled device is NOT infinite. The cube-wide FTL may create at most
  // m_max_blocks physical blocks, derived from the configured HBF capacity:
  // max_blocks = hbf_size / (pages_per_block * page_size). When capacity is
  // exhausted, allocation returns an invalid physical address and the
  // controller completes the affected request with an explicit error.
  unsigned long long m_max_blocks;
  unsigned long long n_capacity_exceeded;
  bool m_capacity_error;

  // Explicit page-to-channel placement table. In placement mode 2, loading
  // failures and pages missing from this table are errors; there is no
  // fallback to an implicit placement policy.
  std::map<unsigned long long, unsigned> m_explicit_channel_map;
  bool m_mapping_error;

  // ── Media management mode (v0.4) ─────────────────────────────────────
  int m_media_mode;                  // 0 = hbf (no GC), 1 = ssd (GC baseline)
  unsigned m_blocks_per_zone;        // blocks per zone
  bool m_zone_remap_enabled;
  unsigned m_zone_remap_threshold;
  unsigned long long n_zone_remaps;  // counted zone-remap events

  // Statistics
  unsigned long long n_translations;
  unsigned long long n_allocations;
  unsigned long long n_gcs;
  unsigned long long n_gc_page_copies;
  unsigned long long n_gc_block_erases;
  unsigned long long n_gc_stall_cycles;   // accumulated GC latency cycles
  unsigned long long n_wl_biased_allocs;  // times wear leveling affected allocation
  unsigned long long n_wl_biased_gcs;     // times wear leveling affected GC victim
};

#endif  // HBF_FTL_H
