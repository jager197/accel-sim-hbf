#include <cassert>
#include <cmath>
#include <cstdio>
#include <string>

#include "gpu-sim.h"
#include "hbf_channel.h"
#include "hbf_controller.h"
#include "hbf_link.h"
#include "hbf_subarray.h"
#include "hbf_topology.h"

linear_to_raw_address_translation::linear_to_raw_address_translation() {}
unsigned cache_config::set_index(new_addr_type) const { return 0; }
unsigned l2_cache_config::set_index(new_addr_type) const { return 0; }

namespace {

void test_ocp_topology_and_tsv() {
  // 16 banks x 8 planes = 128 planes/channel, 4 dies/channel, 2 Core TSV buses
  hbf_topology_t topo(0, 0, 128, 4, 16, 8, 2);
  assert(topo.is_hierarchical());
  assert(topo.dies_per_channel() == 4);
  assert(topo.banks_per_channel() == 16);
  assert(topo.planes_per_bank() == 8);

  // Consecutive DLUs 0..15 stripe across banks 0..15, plane 0
  for (unsigned dlu = 0; dlu < 16; ++dlu) {
    unsigned u = topo.local_unit_of_dlu(dlu);
    hbf_plane_loc_t loc = topo.decode_local_unit(u);
    assert(loc.bank_id == dlu);
    assert(loc.plane_id == 0);
    assert(loc.die_id == dlu / 4);
    assert(loc.tsv_bus_id == dlu % 2);
  }
  // DLUs 16..31 stripe across banks 0..15, plane 1
  for (unsigned dlu = 16; dlu < 32; ++dlu) {
    unsigned u = topo.local_unit_of_dlu(dlu);
    hbf_plane_loc_t loc = topo.decode_local_unit(u);
    assert(loc.bank_id == dlu - 16);
    assert(loc.plane_id == 1);
  }

  // Core TSV serialization: 2 buses @ 128 GB/s on 1000 MHz clock -> 128 B/tick
  hbf_tsv_arbiter_t tsv;
  tsv.configure(2, 128.0);
  assert(tsv.enabled());
  // Two concurrent 4 KiB transfers on bus 0 serialize: 32 + 32 = 64 ticks
  unsigned long long t1 = tsv.reserve(0, 100, 4096);
  unsigned long long t2 = tsv.reserve(0, 100, 4096);
  // Concurrent transfer on bus 1 runs in parallel
  unsigned long long t3 = tsv.reserve(1, 100, 4096);
  assert(t1 == 132);
  assert(t2 == 164);
  assert(t3 == 132);
  assert(tsv.n_contended_transfers == 1);
  assert(tsv.n_wait_ticks == 32);

  // Legacy flat compatibility (planes_per_bank == 0)
  hbf_topology_t flat(2, 16, 8, 4, 16, 0, 0);
  assert(!flat.is_hierarchical());
  assert(flat.local_unit_of_dlu(9) == 1);
  std::printf("  [PASS] test_ocp_topology_and_tsv\n");
}

void test_ucie_link_and_rules() {
  hbf_ucie_spec_t sg1 = hbf_make_ucie_spec(1, 0.0, 4, 10);
  hbf_ucie_spec_t sg2 = hbf_make_ucie_spec(2, 0.0, 4, 10);
  hbf_ucie_spec_t sg3 = hbf_make_ucie_spec(3, 0.0, 4, 10);
  assert(std::fabs(sg1.user_bw_gbps - 48.0) < 1e-6);
  assert(std::fabs(sg2.user_bw_gbps - 96.0) < 1e-6);
  assert(std::fabs(sg3.user_bw_gbps - 192.0) < 1e-6);

  // §5.1.2 188/256 = 73.4375% efficiency (overhead=15) -> 188 GB/s on SG3
  hbf_ucie_spec_t sg3_o15 = hbf_make_ucie_spec(3, 0.0, 4, 15);
  assert(std::fabs(sg3_o15.user_bw_gbps - 188.0) < 1e-6);

  // 4 KiB read wire framing on SG3 (overhead=10): ceil((4096+5)/16)*16 * 256/192
  double wire_4k = hbf_aou_wire_bytes(sg3, 4096, 5);
  double eff_4k = 4096.0 / wire_4k;
  assert(eff_4k > 0.745 && eff_4k < 0.750);

  // Full-duplex independence: simultaneous RX and TX do not stall each other
  hbf_ucie_link_t link;
  link.configure(sg3, 1000.0);  // 256 B/tick raw each direction
  unsigned long long rx_done = link.reserve_rx(0, 4096, 5);
  unsigned long long tx_done = link.reserve_tx(0, 4096, 1);
  assert(rx_done == 22);  // ceil(5482.67 / 256)
  assert(tx_done == 22);
  assert(link.n_rx_stall_ticks == 0 && link.n_tx_stall_ticks == 0);

  // OCP rule checks
  std::string err;
  assert(hbf_validate_ocp_rules(3, 16, 4, 4096, 4032, 64, &err));
  assert(!hbf_validate_ocp_rules(1, 16, 4, 4096, 0, 64, &err));  // SG1 > 8 ch
  assert(!hbf_validate_ocp_rules(3, 16, 3, 4096, 0, 64, &err));  // 3 ports illegal
  assert(!hbf_validate_ocp_rules(3, 16, 4, 4096, 4064, 64, &err));  // crosses 4 KiB
  std::printf("  [PASS] test_ucie_link_and_rules\n");
}

void test_pending_write_forwarding_coverage() {
  hbf_write_coverage_t cov(4096);
  unsigned added = 0;
  assert(cov.add(0, 64, &added) && added == 64);
  assert(cov.add(128, 64, &added) && added == 64);
  // Fully covered sector -> Pending Write Forwarding HIT
  assert(cov.covers_range(0, 64));
  assert(cov.covers_range(128, 64));
  // Unwritten or partially covered sector -> OCP 0xA missing fragment
  assert(!cov.covers_range(64, 64));
  assert(!cov.covers_range(0, 128));
  assert(!cov.covers_range(4032, 64));
  std::printf("  [PASS] test_pending_write_forwarding_coverage\n");
}

void test_bounded_program_suspend() {
  memory_config cfg(nullptr);
  cfg.hbf_tR = 2;
  cfg.hbf_tPROG = 100;
  cfg.hbf_tBERS = 500;
  cfg.hbf_buffer_hit_latency = 1;
  cfg.hbf_buffer_enabled = true;
  cfg.hbf_page_buffers = 2;
  cfg.hbf_prog_suspend_enabled = true;
  cfg.hbf_prog_suspend_latency = 5;
  cfg.hbf_prog_resume_latency = 5;
  cfg.hbf_prog_min_slice = 25;
  cfg.hbf_prog_max_suspends = 2;

  hbf_subarray_t plane(0, &cfg);
  plane.start_program(0, 1);
  assert(plane.get_state() == hbf_subarray_t::PROGRAMMING);

  // Before min_slice (25 ticks), suspend MUST be denied (progress guarantee)
  for (int i = 0; i < 24; ++i) plane.cycle();
  assert(!plane.can_suspend());
  assert(!plane.suspend_program_for_read(5, 2));
  assert(plane.n_prog_suspend_blocked_slice == 1);

  // At tick 25, suspend is allowed
  plane.cycle();
  assert(plane.get_prog_slice_elapsed() == 25);
  assert(plane.can_suspend());
  assert(plane.suspend_program_for_read(5, 2));
  assert(plane.get_state() == hbf_subarray_t::READING);
  assert(plane.has_suspended_program());
  assert(plane.get_remaining_ticks() == 7);  // tSUSP(5) + tR(2)
  assert(plane.get_suspended_prog_remaining() == 75);

  // Advance read to completion
  for (int i = 0; i < 7; ++i) plane.cycle();
  assert(plane.get_state() == hbf_subarray_t::IDLE);
  assert(plane.has_suspended_program());
  assert(!plane.is_idle());  // Still holds paused write until resumed

  // Serve a second queued read while still suspended (zero extra tSUSP overhead!)
  assert(plane.start_read_while_suspended(8, 2));
  assert(plane.get_remaining_ticks() == 2);  // pure tR
  for (int i = 0; i < 2; ++i) plane.cycle();
  assert(plane.get_state() == hbf_subarray_t::IDLE && plane.has_suspended_program());

  // Resume program: tRES=5 overhead first, then 75 real program ticks remaining
  assert(plane.resume_program());
  assert(plane.get_state() == hbf_subarray_t::PROGRAMMING);
  assert(plane.get_remaining_ticks() == 75);
  assert(plane.get_prog_slice_elapsed() == 0);
  assert(!plane.can_suspend());  // Protected during tRES and min_slice!

  // Advance 5 tRES ticks + 24 real program ticks -> still blocked
  for (int i = 0; i < 29; ++i) plane.cycle();
  assert(!plane.can_suspend());
  // 1 more tick reaches 25 real program ticks -> allowed
  plane.cycle();
  assert(plane.get_prog_slice_elapsed() == 25);
  assert(plane.can_suspend());
  assert(plane.suspend_program_for_read(6, 2));
  for (int i = 0; i < 7; ++i) plane.cycle();
  assert(plane.resume_program());

  // After 5 tRES + 25 real prog ticks, 3rd suspend MUST be blocked by max_suspends=2
  for (int i = 0; i < 30; ++i) plane.cycle();
  assert(!plane.can_suspend());
  assert(!plane.suspend_program_for_read(7, 2));
  assert(plane.n_prog_suspend_blocked_cap == 1);

  // Drain program to completion
  while (!plane.is_idle()) plane.cycle();
  assert(plane.n_prog_suspends == 2);
  assert(plane.n_prog_resumes == 2);
  std::printf("  [PASS] test_bounded_program_suspend\n");
}

}  // namespace

int main() {
  test_ocp_topology_and_tsv();
  test_ucie_link_and_rules();
  test_pending_write_forwarding_coverage();
  test_bounded_program_suspend();
  std::printf("test_v05_ocp: ALL PASSED\n");
  return 0;
}
