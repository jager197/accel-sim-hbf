// HBF Phase 2 -> v0.5.0: OCP NAND Plane / Sub-array State Machine
//
// Models one independent NAND plane with dual page latches (OCP §5.3.1.7):
//   - IDLE -> READING -> IDLE (page sense: tR, or latch hit: tBUFF)
//   - IDLE -> PROGRAMMING -> IDLE (page program: tPROG)
//   - IDLE -> ERASING -> IDLE (block erase: tBERS)
//   - v0.5.0 Bounded Program Suspend / Resume:
//       PROGRAMMING -> (suspend after min_prog_slice, +tSUSP) -> READING
//       -> IDLE (has_suspended_program=true) -> (resume, +tRES) -> PROGRAMMING
//
// Explicit physical location (channel, die, bank, plane, TSV bus) replaces
// the opaque flat "subarray" index while keeping backward compatibility.

#ifndef HBF_SUBARRAY_H
#define HBF_SUBARRAY_H

#include <vector>
#include "hbf_topology.h"

class memory_config;

class hbf_subarray_t {
 public:
  enum state_t {
    IDLE = 0,
    READING,
    PROGRAMMING,
    ERASING,
    SUSPENDED
  };

  hbf_subarray_t(unsigned id, const memory_config *config);

  // Explicit physical coordinates inside the OCP hierarchy
  void set_location(const hbf_plane_loc_t &loc) { m_loc = loc; }
  const hbf_plane_loc_t &location() const { return m_loc; }

  // Check if plane can accept a new normal operation (must be idle and have
  // no paused program awaiting resume).
  bool is_idle() const { return m_state == IDLE && !m_has_suspended_program; }
  bool is_op_finished() const { return m_state == IDLE; }
  bool has_suspended_program() const { return m_has_suspended_program; }

  // Bounded Program Suspend checks (progress guarantee via min_prog_slice)
  bool suspend_enabled() const { return m_prog_suspend_enabled; }
  bool can_suspend() const;
  bool try_check_suspend_blocked(bool *blocked_by_slice,
                                 bool *blocked_by_cap) const;

  // Start operations (only valid when IDLE)
  void start_read(unsigned page, unsigned block);
  void start_program(unsigned page, unsigned block);
  void start_erase(unsigned block);

  // Preempt an active PROGRAM to serve a waiting READ on this plane.
  // Returns true if suspension occurred.
  bool suspend_program_for_read(unsigned read_page, unsigned read_block);
  // Serve an additional queued read while program is already suspended (no extra tSUSP).
  bool start_read_while_suspended(unsigned read_page, unsigned read_block);

  // Resume a previously suspended PROGRAM (adds tRES resume overhead).
  // Returns true if a suspended program was resumed.
  bool resume_program();

  // Per-cycle: decrement timing counter, transition IDLE when done
  void cycle();

  // Accessors
  state_t get_state() const { return m_state; }
  unsigned get_id() const { return m_id; }
  unsigned get_curr_page() const { return m_curr_page; }
  unsigned get_curr_block() const { return m_curr_block; }
  unsigned get_remaining_ticks() const { return m_timing_remaining; }
  unsigned get_suspended_prog_remaining() const {
    return m_suspended_prog_remaining;
  }
  unsigned get_prog_slice_elapsed() const { return m_prog_slice_elapsed; }
  unsigned get_prog_suspend_count() const { return m_prog_suspend_count; }
  bool last_read_was_latch_hit() const { return m_last_read_hit; }

  // Statistics
  unsigned long long n_reads;
  unsigned long long n_writes;
  unsigned long long n_erases;
  unsigned pe_cycles;  // program/erase cycle count (wear tracking)

  // Page latch (buffer) statistics
  unsigned long long n_buffer_hits;
  unsigned long long n_buffer_misses;

  // Program suspend statistics (v0.5.0)
  unsigned long long n_prog_suspends;
  unsigned long long n_prog_resumes;
  unsigned long long n_prog_suspend_blocked_slice;
  unsigned long long n_prog_suspend_blocked_cap;

 private:
  unsigned service_read_latches(unsigned page, unsigned block);

  unsigned m_id;
  const memory_config *m_config;
  hbf_plane_loc_t m_loc;

  state_t m_state;
  unsigned m_curr_page;
  unsigned m_curr_block;
  unsigned m_timing_remaining;

  // NAND timing parameters (in DRAM-clock ticks)
  unsigned m_tR;      // page sense latency
  unsigned m_tPROG;   // page program latency
  unsigned m_tBERS;   // block erase latency
  unsigned m_tBUFF;   // page latch hit latency

  // Bounded Program Suspend parameters & saved write context (v0.5.0)
  bool m_prog_suspend_enabled;
  unsigned m_tSUSP;
  unsigned m_tRES;
  unsigned m_prog_min_slice;
  unsigned m_prog_max_suspends;

  bool m_has_suspended_program;
  unsigned m_suspended_prog_remaining;
  unsigned m_suspended_prog_page;
  unsigned m_suspended_prog_block;
  unsigned m_resume_remaining;
  unsigned m_prog_slice_elapsed;
  unsigned m_prog_suspend_count;
  bool m_last_read_hit;

  // Per-plane page latches (OCP §5.3.1.7: >= 2 latches per bank/plane)
  struct hbf_page_buffer_t {
    bool valid;
    unsigned page;
    unsigned block;
  };
  bool m_buffer_enabled;
  std::vector<hbf_page_buffer_t> m_buffers;
  unsigned m_buffer_next;
};

#endif  // HBF_SUBARRAY_H
