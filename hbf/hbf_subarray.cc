// HBF Phase 2 -> v0.5.0: OCP NAND Plane / Sub-array State Machine Implementation

#include "hbf_subarray.h"
#include "gpu-sim.h"

hbf_subarray_t::hbf_subarray_t(unsigned id, const memory_config *config)
    : m_id(id),
      m_config(config),
      m_loc(),
      m_state(IDLE),
      m_curr_page(0),
      m_curr_block(0),
      m_timing_remaining(0),
      m_has_suspended_program(false),
      m_suspended_prog_remaining(0),
      m_suspended_prog_page(0),
      m_suspended_prog_block(0),
      m_resume_remaining(0),
      m_prog_slice_elapsed(0),
      m_prog_suspend_count(0),
      m_last_read_hit(false) {
  m_loc.global_unit_id = id;
  m_loc.local_unit_id = id;
  m_loc.bank_id = id;

  m_tR    = config->hbf_tR;
  m_tPROG = config->hbf_tPROG;
  m_tBERS = config->hbf_tBERS;
  m_tBUFF = config->hbf_buffer_hit_latency;
  m_buffer_enabled = config->hbf_buffer_enabled;

  // Bounded Program Suspend configuration (v0.5.0; disabled by default so
  // legacy configs remain bit-exact).
  m_prog_suspend_enabled = config->hbf_prog_suspend_enabled;
  m_tSUSP = config->hbf_prog_suspend_latency;
  m_tRES = config->hbf_prog_resume_latency;
  m_prog_min_slice = config->hbf_prog_min_slice;
  m_prog_max_suspends = config->hbf_prog_max_suspends;

  unsigned nb = config->hbf_page_buffers;
  if (nb == 0) nb = 2;
  m_buffers.resize(nb);
  for (auto &b : m_buffers) {
    b.valid = false;
    b.page = 0;
    b.block = 0;
  }
  m_buffer_next = 0;

  n_reads   = 0;
  n_writes  = 0;
  n_erases  = 0;
  pe_cycles = 0;

  n_buffer_hits   = 0;
  n_buffer_misses = 0;

  n_prog_suspends = 0;
  n_prog_resumes = 0;
  n_prog_suspend_blocked_slice = 0;
  n_prog_suspend_blocked_cap = 0;
}

unsigned hbf_subarray_t::service_read_latches(unsigned page, unsigned block) {
  bool hit = false;
  if (m_buffer_enabled) {
    for (auto &b : m_buffers) {
      if (b.valid && b.page == page && b.block == block) {
        hit = true;
        break;
      }
    }
  }
  m_last_read_hit = hit;
  if (hit) {
    n_buffer_hits++;
    return m_tBUFF;
  }
  n_buffer_misses++;
  if (m_buffer_enabled) {
    hbf_page_buffer_t &slot = m_buffers[m_buffer_next];
    slot.valid  = true;
    slot.page   = page;
    slot.block  = block;
    m_buffer_next = (m_buffer_next + 1) % m_buffers.size();
  }
  return m_tR;
}

bool hbf_subarray_t::can_suspend() const {
  if (!m_prog_suspend_enabled || m_state != PROGRAMMING ||
      m_resume_remaining > 0 || m_timing_remaining == 0 || m_has_suspended_program) {
    return false;
  }
  if (m_prog_slice_elapsed < m_prog_min_slice) return false;
  if (m_prog_max_suspends > 0 && m_prog_suspend_count >= m_prog_max_suspends)
    return false;
  return true;
}

bool hbf_subarray_t::try_check_suspend_blocked(bool *blocked_by_slice,
                                               bool *blocked_by_cap) const {
  if (blocked_by_slice) *blocked_by_slice = false;
  if (blocked_by_cap) *blocked_by_cap = false;
  if (!m_prog_suspend_enabled || m_state != PROGRAMMING ||
      m_resume_remaining > 0 || m_timing_remaining == 0 || m_has_suspended_program) {
    return false;
  }
  if (m_prog_slice_elapsed < m_prog_min_slice) {
    if (blocked_by_slice) *blocked_by_slice = true;
    return true;
  }
  if (m_prog_max_suspends > 0 && m_prog_suspend_count >= m_prog_max_suspends) {
    if (blocked_by_cap) *blocked_by_cap = true;
    return true;
  }
  return false;
}

void hbf_subarray_t::start_read(unsigned page, unsigned block) {
  m_state      = READING;
  m_curr_page  = page;
  m_curr_block = block;
  m_timing_remaining = service_read_latches(page, block);
  n_reads++;
}

void hbf_subarray_t::start_program(unsigned page, unsigned block) {
  m_state      = PROGRAMMING;
  m_curr_page  = page;
  m_curr_block = block;

  m_timing_remaining = m_tPROG;
  m_resume_remaining = 0;
  m_prog_slice_elapsed = 0;
  m_prog_suspend_count = 0;
  m_has_suspended_program = false;

  if (m_buffer_enabled) {
    hbf_page_buffer_t &slot = m_buffers[m_buffer_next];
    slot.valid  = true;
    slot.page   = page;
    slot.block  = block;
    m_buffer_next = (m_buffer_next + 1) % m_buffers.size();
  }

  n_writes++;
  pe_cycles++;
}

void hbf_subarray_t::start_erase(unsigned block) {
  m_state      = ERASING;
  m_curr_block = block;
  m_timing_remaining = m_tBERS;

  for (auto &b : m_buffers) {
    if (b.valid && b.block == block) {
      b.valid = false;
    }
  }

  n_erases++;
  pe_cycles++;
}

bool hbf_subarray_t::suspend_program_for_read(unsigned read_page,
                                              unsigned read_block) {
  if (!can_suspend()) {
    bool by_slice = false;
    bool by_cap = false;
    if (try_check_suspend_blocked(&by_slice, &by_cap)) {
      if (by_slice) n_prog_suspend_blocked_slice++;
      if (by_cap) n_prog_suspend_blocked_cap++;
    }
    return false;
  }

  // Save remaining active program work and pause it.
  m_has_suspended_program = true;
  m_suspended_prog_remaining = m_timing_remaining;
  m_suspended_prog_page = m_curr_page;
  m_suspended_prog_block = m_curr_block;
  m_prog_suspend_count++;
  n_prog_suspends++;

  // Transition plane to serve the preempting read (+ suspend entry overhead).
  m_state = READING;
  m_curr_page = read_page;
  m_curr_block = read_block;
  unsigned read_ticks = service_read_latches(read_page, read_block);
  m_timing_remaining = m_tSUSP + read_ticks;
  n_reads++;
  return true;
}

bool hbf_subarray_t::start_read_while_suspended(unsigned read_page,
                                                unsigned read_block) {
  if (m_state != IDLE || !m_has_suspended_program) return false;
  m_state = READING;
  m_curr_page = read_page;
  m_curr_block = read_block;
  m_timing_remaining = service_read_latches(read_page, read_block);
  n_reads++;
  return true;
}

bool hbf_subarray_t::resume_program() {
  if (m_state != IDLE || !m_has_suspended_program) return false;
  m_has_suspended_program = false;
  m_state = PROGRAMMING;
  m_curr_page = m_suspended_prog_page;
  m_curr_block = m_suspended_prog_block;
  m_resume_remaining = m_tRES;
  m_timing_remaining = m_suspended_prog_remaining;
  m_prog_slice_elapsed = 0;
  m_suspended_prog_remaining = 0;
  n_prog_resumes++;
  return true;
}

void hbf_subarray_t::cycle() {
  if (m_state == IDLE || m_state == SUSPENDED) return;

  if (m_state == PROGRAMMING) {
    // Finish resume overhead before counting actual NAND program progress.
    if (m_resume_remaining > 0) {
      m_resume_remaining--;
      return;
    }
    m_prog_slice_elapsed++;
  }
  if (m_timing_remaining > 0) {
    m_timing_remaining--;
  }
  if (m_timing_remaining == 0) {
    m_state = IDLE;
  }
}
