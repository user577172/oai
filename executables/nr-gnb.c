/*
 * SPDX-License-Identifier: LicenseRef-CSSL-1.0
 */

/*!
 * \brief Top-level threads for gNodeB
 */

#define _GNU_SOURCE
#undef MALLOC //there are two conflicting definitions, so we better make sure we don't use it at all

#include "common/utils/b210_ra_time.h"
#include "SCHED_NR/nr_rar_timing.h"
#include <fcntl.h> // for SEEK_SET
#include <pthread.h> // for pthread_join
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "common/utils/LOG/log.h"
#include "common/utils/system.h"
#include "PHY/NR_ESTIMATION/nr_ul_estimation.h"
#include "openair1/PHY/NR_TRANSPORT/nr_dlsch.h"
#include "openair1/PHY/NR_TRANSPORT/nr_ulsch.h"
#include "NR_PHY_INTERFACE/NR_IF_Module.h"
#include "PHY/INIT/nr_phy_init.h"
#include "PHY/MODULATION/nr_modulation.h"
#include "PHY/NR_TRANSPORT/nr_transport_proto.h"
#include "PHY/defs_RU.h"
#include "PHY/defs_gNB.h"
#include "PHY/defs_nr_common.h"
#include "PHY/impl_defs_nr.h"
#include "PHY/nr_phy_common/inc/nr_phy_meas.h"
#include "SCHED_NR/phy_frame_config_nr.h"
#include "SCHED_NR/sched_nr.h"
#include "assertions.h"
#include "common/ran_context.h"
#include "common/utils/LOG/log.h"
#include "executables/softmodem-common.h"
#include "nfapi/oai_integration/vendor_ext.h"
#include "nfapi_nr_interface_scf.h"
#include "notified_fifo.h"
#include "thread-pool.h"
#include "time_meas.h"
#include "executables/nr-gnb-slot.h"
#include "utils.h"

#define TICK_TO_US(ts) (ts.trials==0?0:ts.diff/ts.trials)
#define L1STATSSTRLEN 16384
static void rx_func(processingData_L1_t *param, bool signal_completion, processingData_L1tx_t *inline_tx);

// Single-RU acquisition mode ends as soon as PRACH is detected or MAC schedules other UL traffic.
static bool b210_prach_only;
static _Thread_local int msg4_key = -1;
static _Thread_local unsigned msg4_rnti;
/* Owned by the inline RU/MAC thread. Never accelerate an unconfirmed grant. */
static _Thread_local int msg4_wait_key = -1;
static _Thread_local int64_t msg4_wait_tick;
static _Thread_local unsigned msg4_wait_rnti;
static _Thread_local unsigned msg4_quiet_reads;
static _Thread_local struct { int64_t tick, armed_us, first_poll_us; int key; unsigned rnti, polls; } early_grant;
static _Thread_local int64_t decoded_grant_tick;
static _Thread_local struct { int64_t tick; int key; unsigned rnti; } direct_consumed;
static unsigned confirmed_msg3_rnti;
static int64_t short_grant_tick;
bool nr_b210_is_short_grant(int64_t tick) { return tick > 0 && tick == __atomic_load_n(&short_grant_tick,__ATOMIC_ACQUIRE); }
static int64_t confirmed_msg3_tx_reference;
/* Static broadcasts must not enqueue a later hardware timestamp ahead of
 * the legal Msg4 slot for an actual, committed RAR. */
bool nr_b210_reserve_msg4_tx(int64_t target, int64_t now)
{
  const int64_t ref=__atomic_load_n(&confirmed_msg3_tx_reference,__ATOMIC_ACQUIRE);
  if (!ref) return false;
  const int64_t slot = 7680;
  if (now >= ref + 64*slot && now < ref + 128*slot) return true;
  return target >= ref + 116*slot && now < ref + 128*slot && now >= ref - 32*slot;
}

// The inline RU owns these fields. TX and RX references are separate device ticks.
static _Thread_local struct {
  unsigned rnti;
  int key;
  int64_t tx_reference, deadline, hw_sample, host_sample;
  bool advanced;
} msg4_air;
// Only the inline RU thread produces, consumes and realigns these slots.
static _Thread_local struct {
  unsigned rnti;
  int grant_key, target, skip, ru_skip, rf_skip;
  int64_t crc_us, target_tick, deadline, budget_us;
  bool render;
} direct4;
static _Thread_local bool msg4_zero_submit;
static _Thread_local struct { unsigned rnti; int bytes,tbs,rb,fbframe,fbslot; long lead,remain; } short_trace;
/* The cachefix single-UE profile keeps the verified Msg4 feedback sample as
 * the SFN anchor for real post-access UL grants. The radio thread consumes
 * only opportunities published by the ordinary MAC scheduler. */
static unsigned connected_rnti, last_feedback_rnti;
static int connected_key, last_feedback_key;
static int64_t connected_tick, connected_us, last_feedback_tick;
static int64_t connected_ul[256];
static int64_t b210_clock_offset;
// Keep grant lead estimates on the same clock as the RX command thread.
void nr_b210_sync_connected_clock(int64_t ticks) {
  if (__atomic_load_n(&connected_rnti, __ATOMIC_ACQUIRE))
    __atomic_store_n(&b210_clock_offset, ticks, __ATOMIC_RELEASE);
}
static int connected_first[256];
static int64_t connected_now_us(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}
unsigned nr_b210_connected_rnti(void) { return __atomic_load_n(&connected_rnti,__ATOMIC_ACQUIRE); }
void nr_b210_connected_begin(unsigned rnti) {
  if (!last_feedback_tick || last_feedback_rnti != rnti || !getenv("OAI_B210_CONNECTED_WINDOWS")) return;
  connected_key = last_feedback_key;
  connected_tick = last_feedback_tick;
  connected_us = connected_now_us();
  for (unsigned i = 0; i < 256; ++i) __atomic_store_n(&connected_ul[i],0,__ATOMIC_RELAXED);
  __atomic_store_n(&connected_rnti,rnti,__ATOMIC_RELEASE);
  LOG_I(NR_PHY,"CONNECTED_RF_BEGIN rnti=%04x key=%d tick=%ld\n",rnti,connected_key,(long)connected_tick);
}
void nr_b210_connected_end(unsigned rnti) {
  unsigned id = rnti;
  __atomic_compare_exchange_n(&connected_rnti,&id,0,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
}
static int64_t connected_slot_tick(int frame,int slot) {
  const int64_t elapsed = (connected_now_us() - connected_us) / 500;
  const int64_t offset = (frame * 20 + slot - connected_key + 20480) % 20480;
  const int64_t delta = offset + ((elapsed - offset + 30720) / 20480 - 1) * 20480;
  return connected_tick + delta * 7680;
}
/* Reserve time for PHY, RU and USB before committing a connected grant. */
int64_t nr_b210_connected_tx_lead_us(int frame, int slot)
{
  if (!nr_b210_connected_rnti())
    return INT64_MAX;
  const int64_t offset = __atomic_load_n(&b210_clock_offset, __ATOMIC_ACQUIRE);
  const int64_t now = offset + connected_now_us() * 1536 / 100;
  return (connected_slot_tick(frame, slot) - now) * 100 / 1536;
}
void nr_b210_record_connected_ul(const nfapi_nr_ul_tti_request_t *req) {
  unsigned rnti = nr_b210_connected_rnti();
  if (!rnti || !req->n_pdus) return;
  int slot = req->Slot;
  if (slot % 10 < 7) return;
  int first = 14, type = -1;
  for (int i = 0; i < req->n_pdus; ++i) {
    const nfapi_nr_ul_tti_request_number_of_pdus_t *p = &req->pdus_list[i];
    if (!((p->pdu_type == NFAPI_NR_UL_CONFIG_PUSCH_PDU_TYPE && p->pusch_pdu.rnti == rnti) ||
          (p->pdu_type == NFAPI_NR_UL_CONFIG_PUCCH_PDU_TYPE && p->pucch_pdu.rnti == rnti))) continue;
    int sym = p->pdu_type == NFAPI_NR_UL_CONFIG_PUSCH_PDU_TYPE ? p->pusch_pdu.start_symbol_index : p->pucch_pdu.start_symbol_index;
    if (sym < first) { first = sym; type = p->pdu_type; }
  }
  if (first >= 14 || (slot % 10 == 7 && first < 10)) return;
  const int key = req->SFN * 20 + slot;
  const int64_t tick = connected_slot_tick(req->SFN,slot);
  if (__atomic_load_n(&connected_ul[key % 256],__ATOMIC_ACQUIRE) == tick &&
      __atomic_load_n(&connected_first[key % 256],__ATOMIC_RELAXED) <= first) return;
  __atomic_store_n(&connected_first[key % 256],first,__ATOMIC_RELAXED);
  __atomic_store_n(&connected_ul[key % 256],tick,__ATOMIC_RELEASE);
  static unsigned reports;
  if (reports++ < 32) LOG_I(NR_PHY,"CONNECTED_UL_PLAN rnti=%04x rx=%d.%d type=%d first=%d tick=%ld\n",rnti,req->SFN,slot,type,first,(long)tick);
}
int64_t nr_b210_connected_window(int64_t after,int64_t limit) {
  if (!nr_b210_connected_rnti()) return 0;
  int64_t first = 0;
  for (unsigned i=0; i<256; ++i) {
    const int64_t tick=__atomic_load_n(&connected_ul[i],__ATOMIC_ACQUIRE);
    if (!tick) continue;
    const int64_t start=tick/76800*76800+58700;
    if (start>after && start<=limit && (!first || start<first)) first=start;
  }
  return first;
}
int64_t nr_b210_connected_slot(int frame,int slot) {
  if (!nr_b210_connected_rnti()) return 0;
  const int64_t expected = connected_slot_tick(frame,slot);
  return __atomic_load_n(&connected_ul[(frame*20+slot)%256],__ATOMIC_ACQUIRE) == expected ? expected : 0;
}
int nr_b210_connected_first_symbol(int frame,int slot) { return __atomic_load_n(&connected_first[(frame*20+slot)%256],__ATOMIC_RELAXED); }
void nr_b210_retire_connected_slot(int frame,int slot,int64_t tick) {
  __atomic_compare_exchange_n(&connected_ul[(frame*20+slot)%256],&tick,0,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
}

static _Thread_local struct { int key; unsigned rnti; int64_t tick; } feedback4;
int64_t nr_b210_feedback_tick(int frame, int slot, unsigned rnti)
{
  return feedback4.tick && feedback4.key == frame * 20 + slot && (!rnti || feedback4.rnti == rnti) ? feedback4.tick : 0;
}
void nr_b210_msg4_send_result(unsigned tc,size_t sent)
{
  if (!direct4.render || direct4.rnti != tc) return;
  msg4_zero_submit = sent == 0;
  feedback4.tick = 0;
  if (sent && short_trace.rnti == tc && msg4_wait_tick > 0) {
    const int key = short_trace.fbframe * 20 + short_trace.fbslot;
    const int delta = (key - direct4.grant_key + 20480) % 20480;
    if (delta > 0 && delta < 150) {
      feedback4.key = key;
      feedback4.rnti = tc;
      feedback4.tick = msg4_wait_tick + 2740 + (int64_t)delta * 7680;
      last_feedback_tick = feedback4.tick; last_feedback_key = key; last_feedback_rnti = tc;
    }
  }
}
void nr_b210_short_msg4_grant(unsigned rnti,int bytes,int tbs,int rb,int frame,int slot)
{
  short_trace.rnti=rnti; short_trace.bytes=bytes; short_trace.tbs=tbs; short_trace.rb=rb; short_trace.fbframe=frame; short_trace.fbslot=slot;
}
int64_t nr_b210_direct4_target(unsigned rnti) {
  return direct4.render && direct4.rnti == rnti ? direct4.target_tick : 0;
}
int nr_b210_direct4_ru_skip(void) { int n = direct4.ru_skip; direct4.ru_skip = 0; return n; }
int nr_b210_direct4_rf_skip(void) { int n = direct4.rf_skip; direct4.rf_skip = 0; return n; }
// Account only for the interval between this UE's READY and its first matching MAC check.
static _Thread_local struct { unsigned id; int stage, slots; int64_t last, duration[4]; } ready_span;
void nr_b210_ready_stage(int stage)
{
  if (!ready_span.id) return;
  int64_t now = b210_ra_clock(CLOCK_MONOTONIC);
  ready_span.duration[ready_span.stage] += now - ready_span.last;
  ready_span.last = now; ready_span.stage = stage;
  if (stage == 1) ++ready_span.slots;
}
static void start_ready_span(unsigned id)
{
  memset(&ready_span,0,sizeof(ready_span));
  ready_span.id=id; ready_span.stage=3; ready_span.last=b210_ra_clock(CLOCK_MONOTONIC);
}
static void finish_ready_span(unsigned id)
{
  if (!id || ready_span.id != id) return;
  nr_b210_ready_stage(0); ready_span.id=0;
}
static int64_t msg4_radio_now(void)
{
  return msg4_air.hw_sample + (b210_ra_clock(CLOCK_MONOTONIC) - msg4_air.host_sample) * 1536 / 100;
}


bool nr_b210_hold_direct4(unsigned rnti, int frame, int slot)
{
  return direct4.rnti == rnti && direct4.target >= 0 && direct4.grant_key == frame * 20 + slot
      && direct4.target_tick > msg4_radio_now() + 1536;
}
bool nr_b210_current_msg3(int frame, int slot);
int64_t nr_b210_confirmed_msg3_tick(void);
void nr_b210_msg3_ccch_ready(int frame, int slot, unsigned rnti, bool exclusive)
{
  if (!nr_b210_current_msg3(frame,slot) || !getenv("OAI_B210_MSG3_HANDOFF")) return;
  msg4_wait_key = frame * 20 + slot;
  msg4_wait_tick = nr_b210_confirmed_msg3_tick();
  msg4_wait_rnti = rnti;
  feedback4.tick = 0;
  msg4_air.rnti = 0;
  if (exclusive && getenv("OAI_B210_MSG4_AIR") && msg4_air.host_sample) {
    msg4_air.rnti = rnti;
    msg4_air.key = msg4_wait_key;
    msg4_air.tx_reference = __atomic_load_n(&confirmed_msg3_tx_reference, __ATOMIC_ACQUIRE);
    // Conservatively count sf64 from the start of the Msg3 slot (mu=1, 15.36 Msps).
    msg4_air.deadline = msg4_wait_tick + 2740 + 64 * 15360;
    msg4_air.advanced = false;
    start_ready_span(rnti);
    if (direct4.rnti != rnti || direct4.target<0) LOG_I(PHY,"MSG4_AIR_READY rnti=%04x remaining_us=%ld\n",rnti,
          (long)((msg4_air.deadline - msg4_radio_now()) * 100 / 1536));
  }
  msg4_quiet_reads = 0;
}

void nr_b210_mark_msg4(int frame, int slot, unsigned rnti)
{
  if (msg4_key == frame * 20 + slot) {
    msg4_rnti = rnti;
    if (msg4_wait_key >= 0 && msg4_wait_rnti == rnti) {
      if (!direct4.render) LOG_I(PHY,"MSG4_HANDOFF rnti=%04x from=%d.%d to=%d.%d quiet_reads=%u\n",
            rnti,msg4_wait_key/20,msg4_wait_key%20,frame,slot,msg4_quiet_reads);
      msg4_wait_key = -1;
    }
  }
}
bool nr_b210_msg4_identity_only(unsigned rnti)
{
  return rnti && msg4_air.rnti == rnti && getenv("OAI_B210_MSG4_IDENTITY");
}
unsigned nr_b210_current_msg4(void) { return msg4_rnti; }

static __thread bool b210_rx_missing;
static __thread int prach_begin, prach_end;
void nr_b210_prach_slice(int begin, int end) { prach_begin = begin; prach_end = end; }
bool nr_b210_slice_bounds(int *begin, int *end) {
  *begin = prach_begin;
  *end = prach_end;
  return prach_end > prach_begin;
}
static __thread int64_t packet_clock[5];
void nr_b210_packet_trace(int64_t start, int64_t first, int64_t last, int64_t request, int64_t copied) {
  packet_clock[0]=start; packet_clock[1]=first; packet_clock[2]=last; packet_clock[3]=request; packet_clock[4]=copied;
}
void nr_b210_save_trace(prach_item_t *p) {
  if (b210_rx_missing && prach_end == 0) memset(p->packet_clock,0,sizeof(packet_clock)); else memcpy(p->packet_clock, packet_clock, sizeof(packet_clock));
}
void nr_b210_rx_complete(int complete) { b210_rx_missing = !complete; }
bool nr_b210_rx_valid(void) { return !b210_rx_missing; }

// Absolute B210 window tick for a single active access attempt in the lab profile.
static int64_t msg3_window;
static _Thread_local int64_t preamble_window;
static _Thread_local int preamble_key, pending_msg3_key = -1;
static _Thread_local int ul_grant_tag[128];
static _Thread_local int64_t slot_mac_us;
int64_t nr_b210_msg3_window(void) { return __atomic_load_n(&msg3_window, __ATOMIC_ACQUIRE); }
void nr_b210_preamble_window(int64_t tick, int frame, int slot) {
  static _Thread_local int enabled = -1;
  static _Thread_local int periods_to_msg3;
  if (enabled < 0) {
    enabled = getenv("OAI_B210_GRANT_RX") != NULL;
    const char *ahead = getenv("OAI_B210_SL_AHEAD");
    periods_to_msg3 = !ahead || !strcmp(ahead, "78") ? 9 : !strcmp(ahead, "18") ? 3 : 0;
  }
  if (!enabled || slot != 19 || !(frame & 1) || tick % 76800 != 58700) return;
  preamble_window = tick;
  preamble_key = frame * 20 + slot;
  // This profile's initial RAR in slot 17 grants slot 8 of the next even frame.
  // Give the command worker an early hint. MAC confirms the actual allocation below.
  if (periods_to_msg3)
    __atomic_store_n(&msg3_window, tick + periods_to_msg3 * 76800, __ATOMIC_RELEASE);
}
static _Thread_local bool preparing_rar;
/* Value copy of the single data-only grant used to form the actual RAR. */
static _Thread_local struct {
  nfapi_nr_pusch_pdu_t pdu;
  int key;
  bool valid, direct;
  int64_t prepared_us;
} staged_msg3;

void nr_b210_stage_msg3(int frame, int slot, const nfapi_nr_pusch_pdu_t *pdu)
{
  if (!preparing_rar || !getenv("OAI_B210_STAGED_MSG3") || !getenv("OAI_B210_SINGLE_UE"))
    return;
  staged_msg3.valid = pdu->pdu_bit_map == PUSCH_PDU_BITMAP_PUSCH_DATA && pdu->nrOfLayers == 1;
  if (staged_msg3.valid) {
    staged_msg3.key = frame * 20 + slot;
    staged_msg3.pdu = *pdu;
    staged_msg3.prepared_us = b210_ra_clock(CLOCK_MONOTONIC);
  }
}
static _Thread_local int planned_msg3_key = -1;
void nr_b210_grant_slot(int frame, int slot) {
  if (preparing_rar) { planned_msg3_key = frame * 20 + slot; return; }
  if (!preamble_window) return;
  const int key = frame * 20 + slot;
  const int delta = (key - preamble_key + 20480) % 20480;
  if (delta <= 0 || delta > 160) return;
  const int64_t actual = (preamble_window / 76800 * 76800 + 9 * 7680 + (int64_t)delta * 7680) / 76800 * 76800 + 58700;
  __atomic_store_n(&msg3_window, actual, __ATOMIC_RELEASE);
  pending_msg3_key = key;
  preamble_window = 0;
}
/* In this 24-PRB lab profile the grant starts 2740 samples before the
 * slot body. Preserve slots 8/9 and 18/19 for grant, prefix and PRACH I/Q. */
bool nr_b210_quiet_after_msg3(int64_t at, int count)
{
  if (msg4_wait_key < 0 || count != 7680 || !msg4_wait_tick) return false;
  const int64_t gap = at - (msg4_wait_tick + 2740);
  if (gap <= 0 || gap % 7680 || gap > 6 * 7680) return false;
  const int key = (msg4_wait_key + gap / 7680) % 20480;
  if (key % 10 >= 8 || ul_grant_tag[key % 128] == key + 1) return false;
  msg4_quiet_reads++;
  return true;
}

// Preserve RX ring phase and all unrelated outstanding UL grants when catching up.
int nr_b210_msg4_advance(int64_t rx_tick, int64_t now)
{
  msg4_air.host_sample = b210_ra_clock(CLOCK_MONOTONIC);
  msg4_air.hw_sample = now;
  __atomic_store_n(&b210_clock_offset, now - msg4_air.host_sample * 1536 / 100, __ATOMIC_RELEASE);
  if (direct4.render || !msg4_air.rnti || msg4_air.advanced || msg4_wait_key < 0 || msg4_air.deadline <= now)
    return 0;
  const int64_t gap = rx_tick - (msg4_wait_tick + 2740);
  if (gap % 7680 || gap < -20 * 7680 || gap > 128 * 7680) return 0;
  const int rx_delta = gap / 7680;
  const int64_t first_tx = msg4_air.tx_reference + (rx_delta + 18) * INT64_C(7680);
  const int frames = (msg4_air.deadline - first_tx - 4 * 7680) / 153600;
  if (frames <= 0 || frames > 7) return 0;
  for (int i = 0; i < frames * 20; ++i) {
    const int key = (msg4_wait_key + rx_delta + i + 20480) % 20480;
    if (key != msg4_wait_key && ul_grant_tag[key % 128] == key + 1) return 0;
  }
  msg4_air.advanced = true;
  LOG_I(PHY,"MSG4_AIR_ADVANCE rnti=%04x frames=%d rx_delta=%d\n",msg4_air.rnti,frames,rx_delta);
  return frames;
}

// Called inside the normal RA scheduler. Its DL, CCE, PDSCH and ACK allocation checks still apply.
int nr_b210_msg4_opportunity(unsigned rnti, int frame, int slot)
{
  if (!rnti || msg4_air.rnti != rnti || !msg4_air.host_sample) return 1;
  if (ready_span.id == rnti) {
    finish_ready_span(rnti);
    if (!direct4.render) LOG_I(PHY,"MSG4_READY_SPAN rnti=%04x slots=%d io_us=%ld front_us=%ld l1_us=%ld other_us=%ld\n",rnti,ready_span.slots,(long)ready_span.duration[1],(long)ready_span.duration[2],(long)ready_span.duration[3],(long)ready_span.duration[0]);
  }
  const int delta = (frame * 20 + slot - msg4_air.key + 20480) % 20480;
  if (delta >= 10240) return 0;
  const int64_t now = msg4_radio_now();
  const int64_t target = msg4_air.tx_reference + delta * INT64_C(7680);
  const int64_t end = target + 7680;
  if (now >= msg4_air.deadline || end > msg4_air.deadline) {
    LOG_W(NR_MAC,"MSG4_AIR_EXPIRED rnti=%04x tx=%d.%d remaining_us=%ld lead_us=%ld\n",rnti,frame,slot,
          (long)((msg4_air.deadline-now)*100/1536),(long)((target-now)*100/1536));
    msg4_air.rnti = 0;
    msg4_wait_key = -1;
    return -1;
  }
  // Use the last TDD period of the real window and give the waveform the remaining lead.
  if (target < msg4_air.deadline - 5 * 15360 || target <= now + 1536) return 0;
  if (direct4.render) {
    short_trace.lead=(target-now)*100/1536; short_trace.remain=(msg4_air.deadline-now)*100/1536;
  } else LOG_I(NR_MAC,"MSG4_AIR_CANDIDATE rnti=%04x tx=%d.%d lead_us=%ld remaining_us=%ld\n",rnti,frame,slot,
        (long)((target-now)*100/1536),(long)((msg4_air.deadline-now)*100/1536));
  return 1;
}

bool nr_b210_idle_ul(int frame, int slot) {
  if (nr_b210_feedback_tick(frame, slot, 0) || nr_b210_connected_rnti()) return !nr_b210_rx_valid();
  const int key = frame * 20 + slot;
  const int delta = (key - msg4_wait_key + 20480) % 20480;
  if (decoded_grant_tick && nr_b210_current_msg3(frame, slot) && decoded_grant_tick == nr_b210_confirmed_msg3_tick()) return true;
  const bool quiet = msg4_wait_key >= 0 && delta > 0 && delta <= (msg4_air.rnti ? 130 : 6);
  return (quiet || (pending_msg3_key >= 0 && pending_msg3_key != key)) && ul_grant_tag[key % 128] != key + 1;
}
int64_t nr_b210_slot_mac_us(void) { return slot_mac_us; }
bool nr_b210_prach_only(void)
{
  return __atomic_load_n(&b210_prach_only, __ATOMIC_ACQUIRE);
}

void nr_b210_set_prach_only(bool enabled)
{
  if (preparing_rar && !enabled) return;
  __atomic_store_n(&b210_prach_only, enabled, __ATOMIC_RELEASE);
}

// Called under the MAC scheduler lock with both UE lists empty. A rejected
// preamble can briefly leave acquisition mode without ever creating an RA UE.
void nr_b210_mac_idle_rearm(void)
{
  extern bool nr_b210_calendar_live(void);
  if (!preparing_rar && getenv("OAI_B210_MSG4_AIR") && nr_b210_calendar_live() && !nr_b210_prach_only()) {
    nr_b210_set_prach_only(true);
    LOG_I(PHY,"RA_IDLE_REARM no attached or accessing UE\n");
  }
}

// Only a single-cell, static broadcast profile can use the B210 acquisition calendar.
// The worker gets a tag on the same thread that writes the completed time-domain IQ.
static __thread int bcch_tag, b210_tx_key;
static __thread int rar_key = -1;
static __thread uint16_t rar_tc_rnti, transmitting_rar;
static int64_t reserved_rar_tick;
int64_t nr_b210_rar_reservation(void) { return __atomic_load_n(&reserved_rar_tick, __ATOMIC_ACQUIRE); }
bool nr_b210_sending_rar(void) { return transmitting_rar != 0; }

static uint8_t unsent_rar[UINT16_MAX + 1u];
void nr_b210_rar_mark(int frame, int slot, uint16_t tc_rnti)
{
  rar_key = frame*20 + slot;
  rar_tc_rnti = tc_rnti;
  __atomic_store_n(&unsent_rar[tc_rnti], 0, __ATOMIC_RELEASE);
}
void nr_b210_rar_discarded(void)
{
  if (transmitting_rar)
    __atomic_store_n(&unsent_rar[transmitting_rar], 1, __ATOMIC_RELEASE);
}
bool nr_b210_take_unsent_rar(uint16_t tc_rnti)
{
  return __atomic_exchange_n(&unsent_rar[tc_rnti], 0, __ATOMIC_ACQ_REL);
}
bool nr_b210_rar_for_slot(int frame, int slot) { return rar_key == frame * 20 + slot; }
static int64_t rar_now_us(void) {
  struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t);
  return (int64_t)t.tv_sec*1000000 + t.tv_nsec/1000;
}
int nr_b210_tx_key(void) { return b210_tx_key; }
static int bcch_live;
bool nr_b210_calendar_live(void) { return __atomic_load_n(&bcch_live, __ATOMIC_ACQUIRE); }
int nr_b210_bcch_tag(void) { return bcch_tag; }
void nr_b210_bcch_live(int live) { __atomic_store_n(&bcch_live, live, __ATOMIC_RELEASE); }
static uint64_t bcch_hash(uint64_t value, const void *p, size_t count)
{
  const uint8_t *bytes = p;
  for (size_t i = 0; i < count; ++i) value = (value ^ bytes[i]) * UINT64_C(1099511628211);
  return value;
}
static bool bcch_prepare(const NR_Sched_Rsp_t *rsp, int frame, int slot)
{
  static uint64_t signatures[1024][20];
  static int enabled = -1;
  bcch_tag = 0;
  if (enabled < 0) { const char *s = getenv("OAI_B210_BCCH"); enabled = s && !strcmp(s, "1"); }
  if (!enabled || (!nr_b210_prach_only() && !nr_b210_calendar_live()) || slot >= 20) return false;
  const nfapi_nr_dl_tti_request_body_t *body = &rsp->DL_req.dl_tti_request_body;
  if (rsp->UL_dci_req.numPdus) goto other;
  unsigned kind = 0, si_dci = 0, si_data = 0;
  uint64_t sig = UINT64_C(14695981039346656037);
  for (int i = 0; i < body->nPDUs; ++i) {
    const nfapi_nr_dl_tti_request_pdu_t *p = &body->dl_tti_pdu_list[i];
    switch (p->PDUType) {
      case NFAPI_NR_DL_TTI_SSB_PDU_TYPE: {
        const nfapi_nr_dl_tti_ssb_pdu_rel15_t *s = &p->ssb_pdu.ssb_pdu_rel15;
        if (s->SsbBlockIndex || (kind & 1)) goto other;
        sig = bcch_hash(sig, &s->bchPayload, sizeof(s->bchPayload)); kind |= 1; break;
      }
      case NFAPI_NR_DL_TTI_PDCCH_PDU_TYPE: {
        const nfapi_nr_dl_tti_pdcch_pdu_rel15_t *c = &p->pdcch_pdu.pdcch_pdu_rel15;
        if (c->numDlDci != 1 || c->dci_pdu[0].RNTI != 0xffff) goto other;
        sig = bcch_hash(sig, c->dci_pdu[0].Payload, (c->dci_pdu[0].PayloadSizeBits+7)/8);
        ++si_dci; break;
      }
      case NFAPI_NR_DL_TTI_PDSCH_PDU_TYPE: {
        const nfapi_nr_dl_tti_pdsch_pdu_rel15_t *pd = &p->pdsch_pdu.pdsch_pdu_rel15;
        if (pd->rnti != 0xffff || pd->pduIndex >= rsp->TX_req.Number_of_PDUs) goto other;
        const nfapi_nr_pdu_t *tx = &rsp->TX_req.pdu_list[pd->pduIndex];
        if (tx->PDU_index != pd->pduIndex || tx->num_TLV != 1 || tx->TLVs[0].tag != 0 || tx->TLVs[0].length > sizeof(tx->TLVs[0].value.direct)) goto other;
        sig = bcch_hash(sig, tx->TLVs[0].value.direct, tx->TLVs[0].length);
        ++si_data; kind |= 2; break;
      }
      default: goto other;
    }
  }
  if (!kind || si_dci != si_data || si_data > 1) goto other;
  bcch_tag = ((frame * 20 + slot + 1) << 2) | kind;
  sig = bcch_hash(sig, &kind, sizeof(kind));
  if (__atomic_load_n(&bcch_live, __ATOMIC_ACQUIRE)) {
    if (signatures[frame][slot] == sig) return true;
    LOG_W(PHY,"B210 broadcast changed at %d.%d, returning to live scheduling\n", frame, slot);
    goto other;
  }
  signatures[frame][slot] = sig;
  return false;
other:
  bcch_tag = 0;
  if (__atomic_load_n(&bcch_live, __ATOMIC_ACQUIRE)) nr_b210_set_prach_only(false);
  return false;
}

extern void nr_b210_set_rar_payload(uint8_t *,int,int);
enum { rar_rapid_count = 8, rar_ta_radius = 3, rar_wave_count = rar_rapid_count * (2 * rar_ta_radius + 1) };
/* The center TA and its nearest neighbours each have a full RAPID bank. */
static int rar_ta_delta(int group)
{
  return group & 1 ? (group + 1) / 2 : -(group / 2);
}
static int rar_wave_index(int rapid, int delta)
{
  if ((unsigned)rapid >= rar_rapid_count || delta < -rar_ta_radius || delta > rar_ta_radius) return -1;
  const int group = delta > 0 ? 2 * delta - 1 : -2 * delta;
  return group * rar_rapid_count + rapid;
}
static _Thread_local int render_variant, template_rapid, template_ta;
static bool rar_bank_finished(void);
static void tx_func(processingData_L1tx_t *info, bool inline_rx)
{
  int frame_tx = info->frame;
  int slot_tx = info->slot;
  b210_tx_key = frame_tx * 20 + slot_tx;
  int frame_rx = info->frame_rx;
  int slot_rx = info->slot_rx;
  LOG_D(NR_PHY, "%d.%d running tx_func\n", frame_tx, slot_tx);
  PHY_VARS_gNB *gNB = info->gNB;
  NR_IF_Module_t *ifi = gNB->if_inst;
  nfapi_nr_config_request_scf_t *cfg = &gNB->gNB_config;

  T(T_GNB_PHY_DL_TICK, T_INT(gNB->Mod_id), T_INT(frame_tx), T_INT(slot_tx));

  if (slot_rx == 0) {
    reset_active_stats(gNB, frame_rx);
    reset_active_ulsch(gNB, frame_rx);
  }

  clear_slot_beamid(gNB, slot_tx);

  nfapi_nr_slot_indication_scf_t ind = {.header = {.phy_id = 0}, .sfn = frame_tx, .slot = slot_tx};
  start_meas(&gNB->slot_indication_stats);
  // this variable is very big (multiple MB), so we put it into static storage
  // to not overflow the stack while still having it in local (function) scope
  // also, tx_func() is only executed by one thread, serially
  static NR_Sched_Rsp_t sched_response;
  const int64_t mac_begin = inline_rx && (!nr_b210_prach_only() || getenv("OAI_B210_MSG4_DL")) ? rar_now_us() : 0;
  const int since_msg3 = (frame_rx * 20 + slot_rx - msg4_wait_key + 20480) % 20480;
  if (msg4_wait_key >= 0 && since_msg3 > (msg4_air.rnti ? 130 : 6) && since_msg3 < 10240)
    msg4_wait_key = -1;
  msg4_key = inline_rx && getenv("OAI_B210_MSG4_DL") ? frame_tx * 20 + slot_tx : -1;
  msg4_rnti = 0;
  ifi->NR_slot_indication(&ind, &sched_response);
  slot_mac_us = mac_begin ? rar_now_us() - mac_begin : 0;
  stop_meas(&gNB->slot_indication_stats);

  info->gNB = gNB;

  // At this point, MAC scheduler just ran, including scheduling
  // PRACH/PUCCH/PUSCH, so trigger RX chain processing
  if (nr_b210_prach_only()) {
    for (int i = 0; i < sched_response.UL_tti_req.n_pdus; ++i)
      if (sched_response.UL_tti_req.pdus_list[i].pdu_type != NFAPI_NR_UL_CONFIG_PRACH_PDU_TYPE) {
        nr_b210_set_prach_only(false);
        break;
      }
  }
  if (inline_rx && sched_response.UL_tti_req.n_pdus) {
    const int key = sched_response.UL_tti_req.SFN * 20 + sched_response.UL_tti_req.Slot;
    for (int i = 0; i < sched_response.UL_tti_req.n_pdus; ++i)
      if (sched_response.UL_tti_req.pdus_list[i].pdu_type != NFAPI_NR_UL_CONFIG_PRACH_PDU_TYPE)
        ul_grant_tag[key % 128] = key + 1;
  }
  const nfapi_nr_ul_tti_request_t *ul_req = &sched_response.UL_tti_req;
  if (inline_rx) nr_b210_record_connected_ul(ul_req);
  bool already_decoded = inline_rx && decoded_grant_tick > 0 && direct_consumed.tick == decoded_grant_tick &&
                         decoded_grant_tick == nr_b210_confirmed_msg3_tick() && ul_req->n_pdus == 1 &&
                         ul_req->n_group == 1 && ul_req->groups_list[0].n_ue == 1 &&
                         ul_req->groups_list[0].ue_list[0].pdu_idx == 0 && nr_b210_current_msg3(ul_req->SFN, ul_req->Slot) &&
                         ul_req->pdus_list[0].pdu_type == NFAPI_NR_UL_CONFIG_PUSCH_PDU_TYPE &&
                         ul_req->pdus_list[0].pusch_pdu.rnti == direct_consumed.rnti &&
                         ul_req->SFN * 20 + ul_req->Slot == direct_consumed.key;
  if (!already_decoded)
    nr_save_ul_tti_req(gNB, &sched_response.UL_tti_req);
  if (!already_decoded && inline_rx && !preparing_rar && sched_response.UL_tti_req.n_pdus == 1 &&
      nr_b210_current_msg3(sched_response.UL_tti_req.SFN, sched_response.UL_tti_req.Slot) &&
      sched_response.UL_tti_req.pdus_list[0].pdu_type == NFAPI_NR_UL_CONFIG_PUSCH_PDU_TYPE &&
      getenv("OAI_B210_EARLY_GRANT_DECODE")) {
    const nfapi_nr_pusch_pdu_t *pdu = &sched_response.UL_tti_req.pdus_list[0].pusch_pdu;
    const NR_DL_FRAME_PARMS *fp = &gNB->frame_parms;
    if (fp->nb_antennas_rx == 1 && fp->N_RB_UL == 24 && fp->ofdm_symbol_size == 512 &&
        fp->symbols_per_slot == 14 && fp->numerology_index == 1 && pdu->rnti == __atomic_load_n(&confirmed_msg3_rnti,__ATOMIC_ACQUIRE)) {
      early_grant.key = sched_response.UL_tti_req.SFN * 20 + sched_response.UL_tti_req.Slot;
      early_grant.rnti = pdu->rnti;
        staged_msg3.direct = false;
        early_grant.tick = nr_b210_confirmed_msg3_tick();
        early_grant.armed_us = rar_now_us();
        early_grant.first_poll_us = 0;
        early_grant.polls = 0;
    }
  }
  LOG_D(NR_PHY, "Trigger RX for %d.%d\n", frame_rx, slot_rx);
  RU_t *ru = gNB->RU_list[0];
  // An independent timed burst is optional for this B210 configuration.
  // Other transports may require explicit writes even for silent slots.
  const char *args = ru->openair0_cfg.sdr_addrs;
  const char *option = args ? strstr(args, "oai_sparse_tx=1") : NULL;
  const bool sparse_b210 = option && (option == args || option[-1] == ',')
                            && (option[sizeof("oai_sparse_tx=1") - 1] == ',' || option[sizeof("oai_sparse_tx=1") - 1] == 0)
                            && ru->rfdevice.type == USRP_B200_DEV
                            && cfg->cell_config.frame_duplex_type.value == TDD
                            && !get_softmodem_params()->continuous_tx && !IS_SOFTMODEM_RFSIM;
  if (inline_rx) {
    // The RU owns this slot and runs RX immediately after its timed TX.
  } else if (!sparse_b210 || nr_slot_select(cfg, frame_rx, slot_rx) != NR_DOWNLINK_SLOT) {
    notifiedFIFO_elt_t *res = newNotifiedFIFO_elt(sizeof(processingData_L1_t), 0, &gNB->resp_L1, NULL);
    processingData_L1_t *syncMsg = NotifiedFifoData(res);
    syncMsg->gNB = gNB;
    syncMsg->frame_rx = frame_rx;
    syncMsg->slot_rx = slot_rx;
    syncMsg->timestamp_tx = info->timestamp_tx;
    res->key = slot_rx;
    pushNotifiedFIFO(&gNB->resp_L1, res);
  } else {
    T(T_GNB_PHY_UL_TICK, T_INT(gNB->Mod_id), T_INT(frame_rx), T_INT(slot_rx));
  }

  // Nothing in this slot can generate IQ. The next occupied slot clears its
  // resource grid before use and the B210 timestamps every occupied burst.
  if (sparse_b210 && !ru->sf_extension && !gNB->common_vars.analog_bf && !gNB->prs_vars.NumPRSResources
      && !sched_response.DL_req.dl_tti_request_body.nPDUs && !sched_response.UL_dci_req.numPdus
      && !sched_response.TX_req.Number_of_PDUs)
    return;
  if (sparse_b210 && bcch_prepare(&sched_response, frame_tx, slot_tx))
    return;
  const bool variants = preparing_rar && rar_key == frame_tx * 20 + slot_tx
    && sched_response.TX_req.Number_of_PDUs == 1 && sched_response.TX_req.pdu_list[0].num_TLV == 1
    && sched_response.TX_req.pdu_list[0].TLVs[0].tag == 0 && sched_response.TX_req.pdu_list[0].TLVs[0].length >= 9;
  uint8_t *tb = variants ? (uint8_t *)sched_response.TX_req.pdu_list[0].TLVs[0].value.direct : NULL;
  for (int v = 0; v < (variants ? rar_wave_count : 1); ++v) {
    if (variants) {
      if (v && rar_bank_finished()) break;
      const int rapid = (template_rapid + v) % rar_rapid_count;
      const int delta = rar_ta_delta(v / rar_rapid_count);
      const int ta = template_ta + delta;
      if (ta < 0 || ta > 3846) continue;
      render_variant = rar_wave_index(rapid, delta);
      nr_b210_set_rar_payload(tb,rapid,ta);
      rar_key = frame_tx * 20 + slot_tx;
    }
    int tx_slot_type = nr_slot_select(cfg, frame_tx, slot_tx);
    int64_t rar_stage[3] = {0};
    int64_t msg4_phy_begin = 0, msg4_phy_end = 0, msg4_ru_end = 0;
    if (tx_slot_type == NR_DOWNLINK_SLOT || tx_slot_type == NR_MIXED_SLOT) {
      START_MEAS_FULL_SLOT(&info->gNB->phy_proc_tx, tx_slot_type, NR_DOWNLINK_SLOT);
      START_MEAS_FULL_SLOT(&info->gNB->gnb_tx_procedures_stats, tx_slot_type, NR_DOWNLINK_SLOT);
      const bool rar = inline_rx && rar_key == frame_tx*20+slot_tx;
      const int64_t before_phy = (rar || msg4_rnti) ? rar_now_us() : 0;
      phy_procedures_gNB_TX(info->gNB, &sched_response.DL_req, &sched_response.TX_req, &sched_response.UL_dci_req, frame_tx,slot_tx);
      const int64_t after_phy = (rar || msg4_rnti) ? rar_now_us() : 0;
      STOP_MEAS_FULL_SLOT(&info->gNB->gnb_tx_procedures_stats, tx_slot_type, NR_DOWNLINK_SLOT);

      START_MEAS_FULL_SLOT(&info->gNB->ru_tx_func_stats, tx_slot_type, NR_DOWNLINK_SLOT);

      // split 7.2 precoding
      if (ru->feptx_prec)
        ru->feptx_prec(ru,frame_tx,slot_tx);

      // split 8 precoding and IDFT
      if (ru->feptx_ofdm)
        ru->feptx_ofdm(ru, frame_tx, slot_tx);

      if (msg4_rnti) {
        msg4_phy_begin = before_phy; msg4_phy_end = after_phy; msg4_ru_end = rar_now_us();
      }
      if (rar) { transmitting_rar = rar_tc_rnti; rar_key = -1; rar_stage[0]=before_phy; rar_stage[1]=after_phy; rar_stage[2]=rar_now_us(); }
      STOP_MEAS_FULL_SLOT(&info->gNB->ru_tx_func_stats, tx_slot_type, NR_DOWNLINK_SLOT);
      STOP_MEAS_FULL_SLOT(&info->gNB->phy_proc_tx, tx_slot_type, NR_DOWNLINK_SLOT);
    }

    // beam API - fill TX and/or RX beam IDs
    if (gNB->common_vars.analog_bf) {
      if (ru->fh_south_ctrl)
        ru->fh_south_ctrl(ru, frame_tx, slot_tx, info->timestamp_tx);
    }

    if (tx_slot_type == NR_DOWNLINK_SLOT || tx_slot_type == NR_MIXED_SLOT || get_softmodem_params()->continuous_tx || IS_SOFTMODEM_RFSIM) {
      if (ru->fh_south_out)
        ru->fh_south_out(ru, frame_tx, slot_tx, info->timestamp_tx);
      if (msg4_phy_begin) {
      extern void nr_report_short_msg4(int,int,unsigned);
      nr_report_short_msg4(frame_tx,slot_tx,msg4_rnti);
      if (short_trace.rnti==msg4_rnti) {
        LOG_I(NR_MAC,"MSG4_AIR_CANDIDATE rnti=%04x tx=%d.%d lead_us=%ld remaining_us=%ld deferred=1\n",msg4_rnti,frame_tx,slot_tx,short_trace.lead,short_trace.remain);
        LOG_I(NR_MAC,"MSG4_IDENTITY rnti=%04x bytes=%d tbs=%d rb=%d feedback=%d.%d deferred=1\n",msg4_rnti,short_trace.bytes,short_trace.tbs,short_trace.rb,short_trace.fbframe,short_trace.fbslot);
        short_trace.rnti=0;
      }
    }
    if (msg4_phy_begin)
      LOG_I(PHY, "MSG4_DL tx=%d.%d rnti=%04x mac_slot_us=%ld phy_us=%ld ru_us=%ld output_us=%ld\n",
            frame_tx, slot_tx, msg4_rnti, (long)slot_mac_us, (long)(msg4_phy_end-msg4_phy_begin),
            (long)(msg4_ru_end-msg4_phy_end), (long)(rar_now_us()-msg4_ru_end));
    msg4_rnti = 0;
    msg4_key = -1;
    transmitting_rar = 0;
    if (rar_stage[0] && nr_rar_timing.active) {
      const nr_rar_timing_t *t = &nr_rar_timing;
      LOG_I(NR_PHY, "RAR_PHY tx=%d.%d mode=%d queue=%ld ctrl=%ld pdsch=%ld coding=%ld ldpc=%ld join=%ld\n",
            frame_tx, slot_tx, t->mode, (long)(t->control_start - t->queued), (long)(t->control_end - t->control_start),
            (long)(t->data_end - t->data_start), (long)(t->encoder_end - t->encoder_start), (long)(t->ldpc_end - t->ldpc_start),
            (long)(t->joined ? t->joined - t->data_end : 0));
    }
    if (rar_stage[0]) LOG_I(NR_PHY,"RAR_RENDER tx=%d.%d before_phy=%ld after_phy=%ld after_ru=%ld done=%ld\n",frame_tx,slot_tx,(long)rar_stage[0],(long)rar_stage[1],(long)rar_stage[2],(long)rar_now_us());
    }
    if (rar_stage[0] && __atomic_load_n(&unsent_rar[rar_tc_rnti], __ATOMIC_ACQUIRE))
      nr_rar_prepare_encoder();
  }
  if (variants) nr_b210_set_rar_payload(tb,template_rapid,template_ta);
}

typedef size_t (*planned_send_t)(void *, int64_t, int64_t, const int32_t *, size_t, int);
static struct {
  pthread_mutex_t lock;
  int64_t expected, virtual_rx, tx_tick, target;
  int mod, frame, rapid, ta, threshold, msg3, tx_key;
  uint64_t mask;
  uint16_t tc;
  bool attempted, sent, short_grant;
  size_t count;
  int32_t iq[rar_wave_count][7680];
  int64_t wave_tick[rar_wave_count], wave_target[rar_wave_count];
  size_t wave_count[rar_wave_count];
  planned_send_t send;
  void *radio;
} plan = {.lock = PTHREAD_MUTEX_INITIALIZER};
extern bool nr_b210_authorize_grant(int,uint16_t,int,int);
extern bool nr_b210_claim_grant(int,uint16_t,int,int);
extern bool nr_b210_apply_grant(int,uint16_t,int,int,int,int,int64_t);
static bool preapproved_radio;
static int64_t committed_radio_us;
extern bool nr_b210_confirm_grant(int,uint16_t,int,int,int,int);
static _Thread_local int64_t render_until_us;
void nr_b210_plan_budget(int64_t until_tx_us) {
  // Reserve the last 9 ms for reception and another 8 ms for one final render.
  if (preparing_rar) render_until_us = rar_now_us() + until_tx_us - 17000;
}
static bool rar_bank_finished(void) {
  pthread_mutex_lock(&plan.lock);
  bool done = plan.attempted || (render_until_us && rar_now_us() >= render_until_us);
  pthread_mutex_unlock(&plan.lock);
  return done;
}
static _Thread_local int learned_rapid = -1, learned_ta;
static _Thread_local int ahead_frame = -1;
extern uint16_t nr_b210_plan_ra(int,int,int,int,int);
extern void nr_b210_abort_ra(int,uint16_t);
void nr_b210_learn_ro0(int rapid, int ta) { learned_rapid = rapid; learned_ta = ta; }
bool nr_b210_preparing(void) { return preparing_rar; }
bool nr_b210_plan_wants(int64_t tick) { return tick > 0 && tick == __atomic_load_n(&plan.expected,__ATOMIC_ACQUIRE); }
void nr_b210_forget_radio(void *radio) {
  pthread_mutex_lock(&plan.lock);
  if (plan.radio == radio) { plan.send = NULL; __atomic_store_n(&plan.expected,0,__ATOMIC_RELEASE); }
  pthread_mutex_unlock(&plan.lock);
}
static int learned_grant_periods;
static int64_t confirmed_msg3_tick;
static int confirmed_msg3_key;
static int64_t confirmed_prach_tick;
bool nr_b210_current_msg3(int frame,int slot) {
  return __atomic_load_n(&confirmed_msg3_key,__ATOMIC_ACQUIRE) == 1 + frame * 20 + slot;
}
bool nr_b210_between_msg1_msg3(int64_t at,int n) {
  if (n != 7680 || !__atomic_load_n(&confirmed_msg3_key,__ATOMIC_ACQUIRE)) return false;
  const int64_t prach = __atomic_load_n(&confirmed_prach_tick,__ATOMIC_ACQUIRE);
  const int64_t target = __atomic_load_n(&confirmed_msg3_tick,__ATOMIC_ACQUIRE);
  return prach && at >= prach + 18100 && at + n <= target + 2740;
}
int64_t nr_b210_confirmed_msg3_tick(void) { return __atomic_load_n(&confirmed_msg3_tick,__ATOMIC_ACQUIRE); }
int nr_b210_grant_periods(void) { return __atomic_load_n(&learned_grant_periods, __ATOMIC_ACQUIRE); }
void nr_b210_store_wave(void *radio, planned_send_t send, int64_t tick, int64_t target, const int32_t *iq, size_t count) {
  if (!preparing_rar || !count || count > 7680 || planned_msg3_key < 0 || transmitting_rar != plan.tc) return;
  pthread_mutex_lock(&plan.lock);
  if (preapproved_radio && !plan.mask && !nr_b210_authorize_grant(plan.mod, plan.tc, plan.frame, planned_msg3_key)) {
    pthread_mutex_unlock(&plan.lock);
    return;
  }
  const int64_t at = plan.virtual_rx + target - tick;
  plan.tx_tick = tick; plan.target = target; plan.count = count; plan.send = send; plan.radio = radio;
  plan.msg3 = planned_msg3_key; plan.tx_key = b210_tx_key;
  plan.short_grant = staged_msg3.valid && staged_msg3.key == planned_msg3_key && staged_msg3.pdu.rnti == plan.tc
                     && staged_msg3.pdu.start_symbol_index == 0 && staged_msg3.pdu.nr_of_symbols == 7;
  plan.wave_tick[render_variant] = tick;
  plan.wave_target[render_variant] = target;
  plan.wave_count[render_variant] = count;
  const int slots = (plan.msg3 - plan.frame * 20 - 19 + 20480) % 20480;
  const int periods = (9 + slots) / 10;
  __atomic_store_n(&learned_grant_periods, slots > 0 && plan.msg3 % 20 == 8 && periods < 4 ? periods : 0, __ATOMIC_RELEASE);
  memcpy(plan.iq[render_variant], iq, count * sizeof(*iq));
  plan.mask |= UINT64_C(1) << render_variant;
  __atomic_store_n(&plan.expected,at / 76800 * 76800 + 58700,__ATOMIC_RELEASE);
  pthread_mutex_unlock(&plan.lock);
}
// RO 0 is the first occasion and uses the untouched slot-entry noise estimate.
// Commit only on the current window's real correlation, matching RAPID and TA.
void nr_b210_plan_detect(int64_t tick, int rapid, int ta, int energy) {
  if (!nr_b210_plan_wants(tick)) return;
  pthread_mutex_lock(&plan.lock);
  const int variant = rar_wave_index(rapid, ta - plan.ta);
  if (nr_b210_plan_wants(tick) && !plan.attempted && plan.send && energy > plan.threshold
      && variant >= 0 && (plan.mask & (UINT64_C(1) << variant))
      && (preapproved_radio ? nr_b210_claim_grant(plan.mod,plan.tc,plan.frame,plan.msg3)
                                : nr_b210_confirm_grant(plan.mod,plan.tc,plan.frame,plan.msg3,rapid,ta))) {
    plan.rapid = rapid;
    plan.ta = ta;
    plan.attempted = true;
    const int delta = (plan.msg3 - (plan.frame * 20 + 19) + 20480) % 20480;
    if (delta > 0 && delta <= 160) {
      const int64_t rx = (tick / 76800 * 76800 + 9 * 7680 + (int64_t)delta * 7680) / 76800 * 76800 + 58700;
      __atomic_store_n(&msg3_window,rx,__ATOMIC_RELEASE);
      const int64_t submit_us = rar_now_us();
    plan.sent = plan.send(plan.radio,plan.wave_tick[variant],plan.wave_target[variant],plan.iq[variant],plan.wave_count[variant],plan.tx_key) == plan.wave_count[variant];
      if (plan.sent) {
        committed_radio_us = submit_us;
      __atomic_store_n(&confirmed_prach_tick,tick,__ATOMIC_RELEASE);
        const int dl_slots = (plan.msg3 - plan.tx_key + 20480) % 20480;
        __atomic_store_n(&confirmed_msg3_tx_reference, plan.wave_target[variant] + (int64_t)dl_slots * 7680, __ATOMIC_RELEASE);
        __atomic_store_n(&short_grant_tick,plan.short_grant ? rx : 0,__ATOMIC_RELEASE);
        __atomic_store_n(&confirmed_msg3_rnti,plan.tc,__ATOMIC_RELEASE);
      __atomic_store_n(&confirmed_msg3_tick,rx,__ATOMIC_RELEASE);
        __atomic_store_n(&confirmed_msg3_key,1+plan.msg3,__ATOMIC_RELEASE);
      }
      else __atomic_store_n(&msg3_window,0,__ATOMIC_RELEASE);
    }
    LOG_I(PHY,"RAR_COMMIT rx=%d.19 tick=%ld tc=%04x rapid=%d ta=%d energy=%d sent=%d msg3=%d.%d\n",
          plan.frame,tick,plan.tc,rapid,ta,energy,plan.sent,plan.msg3/20,plan.msg3%20);
  }
  if (!plan.attempted && energy > plan.threshold) {
    static unsigned misses;
    if (misses++ < 32) LOG_I(PHY,"RAR_PLAN different rx=%d.19 expected=%d/%d observed=%d/%d tick=%ld\n",plan.frame,plan.rapid,plan.ta,rapid,ta,tick);
  }
  pthread_mutex_unlock(&plan.lock);
}
bool nr_b210_plan_claimed(int frame,int slot,int rapid,int symbol,int ta) {
  if (ahead_frame < 0 || !nr_b210_plan_wants(packet_clock[0]) || frame != ahead_frame || slot != 19 || symbol) return false;
  pthread_mutex_lock(&plan.lock);
  bool used = plan.sent && rapid == plan.rapid && ta == plan.ta;
  pthread_mutex_unlock(&plan.lock);
  return used;
}
static void prepare_next_rar(processingData_L1tx_t *tx, RU_t *ru) {
  if (!ru || tx->slot_rx != 18 || tx->slot != 16 || !(tx->frame_rx & 1) || learned_rapid < 0 || ahead_frame >= 0
      || !nr_b210_prach_only() || !nr_b210_calendar_live() || !getenv("OAI_B210_PLAN_RAR")
      || tx->gNB->prach_energy_counter != NUM_PRACH_RX_FOR_NOISE_ESTIMATE || ru->sl_ahead != 18
      || ru->rfdevice.type != USRP_B200_DEV || ru->nr_frame_parms->samples_per_subframe != 15360) return;
  processingData_L1tx_t next = *tx;
  next.slot_rx = 19; next.slot = 17; next.timestamp_tx += 7680;
  uint16_t tc = nr_b210_plan_ra(tx->gNB->Mod_id,tx->gNB->CC_id,tx->frame_rx,learned_rapid,learned_ta);
    if (!tc) return;
  if (getenv("OAI_B210_MSG4_DIRECT")) {
    extern void nr_b210_prime_msg4_qpsk(unsigned,unsigned);
    extern void nr_msg4_prepare_control(PHY_VARS_gNB *, unsigned);
    nr_msg4_prepare_control(tx->gNB,tc);
    nr_b210_prime_msg4_qpsk(tc,tx->gNB->gNB_config.cell_config.phy_cell_id.value);
  }
  ahead_frame = tx->frame_rx;
  render_variant = template_rapid = learned_rapid; template_ta = learned_ta;
  render_until_us = 0; plan.mask = 0; plan.mod = tx->gNB->Mod_id;
  plan.frame = ahead_frame; plan.rapid = learned_rapid; plan.ta = learned_ta; plan.tc = tc;
  plan.threshold = tx->gNB->measurements.prach_I0 + tx->gNB->prach_thres;
  plan.virtual_rx = next.timestamp_tx - 18 * 7680 + ru->ts_offset;
  plan.attempted = plan.sent = false; plan.count = 0; planned_msg3_key = -1;
  openair0_config_t *cfg = ru->rfdevice.openair0_cfg;
  __atomic_store_n(&reserved_rar_tick,next.timestamp_tx + ru->ts_offset - cfg->command_line_sample_advance - cfg->tx_sample_advance,__ATOMIC_RELEASE);
  preapproved_radio = getenv("OAI_B210_RA_RECOVERY") && getenv("OAI_B210_SINGLE_UE") && ru->nr_frame_parms->numerology_index == 1;
  committed_radio_us = 0;
  staged_msg3.valid = false;
  preparing_rar = true;
  tx_func(&next,true);
  preparing_rar = false;
  nr_b210_set_prach_only(true);
  static unsigned reports;
  if (reports++ < 10) LOG_I(PHY,"RAR_PLAN prepared rx=%d.19 tc=%04x expected=%ld count=%zu grant=%d mask=%014llx\n",ahead_frame,tc,plan.expected,plan.count,planned_msg3_key,(unsigned long long)plan.mask);
}
static void finish_plan(int mod) {
  pthread_mutex_lock(&plan.lock);
  __atomic_store_n(&plan.expected,0,__ATOMIC_RELEASE);
  const bool sent = plan.sent;
  const bool grant = planned_msg3_key >= 0;
  const uint16_t tc = plan.tc;
  if (sent) pending_msg3_key = plan.msg3;
  else if (grant) __atomic_store_n(&unsent_rar[tc],1,__ATOMIC_RELEASE);
  plan.send = NULL; plan.radio = NULL;
  pthread_mutex_unlock(&plan.lock);
  if (sent && preapproved_radio && !nr_b210_apply_grant(mod,tc,plan.frame,plan.msg3,plan.rapid,plan.ta,committed_radio_us))
    LOG_W(NR_MAC, "RA_RADIO_CONTEXT_GONE tc=%04x grant=%d\n", tc, plan.msg3);
  if (!grant) nr_b210_abort_ra(mod,tc);
  if (preapproved_radio ? sent : grant) nr_b210_set_prach_only(false);
  __atomic_store_n(&reserved_rar_tick,0,__ATOMIC_RELEASE);
  ahead_frame = -1;
}
extern bool nr_b210_copy_rotated_tail(int64_t, int, int, c16_t *);
static void rotate_ul_slot(PHY_VARS_gNB *gNB, int slot_rx, int64_t tick, int active_rb)
{
    if (gNB->phase_comp) {
      const NR_DL_FRAME_PARMS *fp = &gNB->frame_parms;
      const uint soffset = (slot_rx % RU_RX_SLOT_DEPTH) * fp->symbols_per_slot * fp->ofdm_symbol_size;
      for (int aa = 0; aa < fp->nb_antennas_rx; aa++) {
        for (int sym = 0; sym < fp->symbols_per_slot; sym++) {
          c16_t *this_symbol = gNB->common_vars.rxdataF[aa] + soffset + sym * fp->ofdm_symbol_size;
          if (tick && !aa && !(sym & 1) && nr_b210_copy_rotated_tail(tick,slot_rx,sym,this_symbol)) break;
        apply_nr_rotation_symbol_fftshifted_RX(fp->symbols_per_slot,
                                                 fp->slots_per_subframe,
                                                 fp->timeshift_symbol_rotation,
                                                 this_symbol,
                                                 fp->symbol_rotation[1],
                                                 active_rb ? active_rb : fp->N_RB_UL,
                                                 slot_rx,
                                                 sym);
        }
      }
    }
}

extern bool nr_b210_copy_grant_fft(int64_t, int, c16_t *, bool *);
extern void nr_b210_drop_past_pusch(PHY_VARS_gNB *gNB, int frame, int slot);
extern bool nr_b210_take_msg3_job(PHY_VARS_gNB *, int, int, unsigned, NR_gNB_PUSCH_job_t *);
extern void nr_b210_receive_msg3_job(PHY_VARS_gNB *, int, int, NR_UL_IND_t *, NR_gNB_PUSCH_job_t *);

/* The inline RU exclusively owns the live L1 buffers and job consumer. The
 * hardware worker publishes FFTs only. All grants and HARQ/CRC processing
 * stay on the normal MAC/PHY thread; never drop an earlier queue head. */
// Pick a downlink with real radio time remaining as soon as the real UL CRC is known.
static void plan_direct4(processingData_L1tx_t *tx, unsigned rnti, int key, int64_t rx_tick)
{
  direct4.rnti = 0;
  direct4.target = -1;
  if (!getenv("OAI_B210_MSG4_DIRECT") || !msg4_air.host_sample) return;
  direct4.crc_us = b210_ra_clock(CLOCK_MONOTONIC);
  direct4.rnti = rnti;
  direct4.grant_key = key;
  const int64_t now = msg4_radio_now();
  direct4.deadline = rx_tick + 2740 + 64 * INT64_C(15360);
  direct4.budget_us = (direct4.deadline - now) * 100 / 1536;
  const int64_t ref = __atomic_load_n(&confirmed_msg3_tx_reference, __ATOMIC_ACQUIRE);
  if (ref <= 0 || direct4.deadline <= now) return;
  const int current = tx->frame * 20 + tx->slot;
  const int rxkey = tx->frame_rx * 20 + tx->slot_rx;
  for (int delta = 127; delta >= 116; --delta) {
    const int candidate = (key + delta) % 20480;
    const int64_t target = ref + delta * INT64_C(7680);
    extern bool nr_b210_msg4_has_feedback(unsigned, int) __attribute__((weak));
    if (nr_b210_msg4_has_feedback && !nr_b210_msg4_has_feedback(rnti,candidate%20)) continue;
    if (target + 7680 > direct4.deadline || target <= now + 1536) continue;
    if (nr_slot_select(&tx->gNB->gNB_config,candidate / 20,candidate % 20) != NR_DOWNLINK_SLOT) continue;
    const int skip = (candidate - current + 20480) % 20480;
    if (skip < 1 || skip > 160) continue;
    bool free = true;
    for (int n = 0; n <= skip; ++n) {
      const int k = (rxkey + n) % 20480;
      if (k != key && ul_grant_tag[k % 128] == k + 1) { free = false; break; }
    }
    if (!free) continue;
    direct4.target = candidate;
    direct4.target_tick = target;
    direct4.skip = skip;
    break;
  }
}

static void submit_decoded_msg4(processingData_L1tx_t *tx)
{
  PHY_VARS_gNB *gNB = tx->gNB;
  if (!direct4.rnti) return;
  extern bool nr_b210_direct4_held(unsigned) __attribute__((weak));
  extern void nr_b210_flush_direct4(unsigned) __attribute__((weak));
  const unsigned id = direct4.rnti;
  const int64_t after_mac = b210_ra_clock(CLOCK_MONOTONIC);
  const int64_t lead = direct4.target < 0 ? 0 : (direct4.target_tick-msg4_radio_now())*100/1536;
  bool tried = false;
  if (direct4.target >= 0 && msg4_air.rnti == id && nr_b210_direct4_held && nr_b210_direct4_held(id) && lead > 100) {
    processingData_L1tx_t next = *tx;
    const int rx = (tx->frame_rx * 20 + tx->slot_rx + direct4.skip) % 20480;
    next.frame_rx = rx / 20; next.slot_rx = rx % 20;
    next.frame = direct4.target / 20; next.slot = direct4.target % 20;
    next.timestamp_tx += direct4.skip * INT64_C(7680);
    msg4_zero_submit=false;
    direct4.render = true;
    tx_func(&next, true);
    direct4.render = false;
    if (msg4_zero_submit) {
      /* No IQ entered UHD. Release this exclusive access attempt before
       * forwarding its held CCCH to RRC, using the normal MAC teardown. */
      nr_b210_abort_ra(gNB->Mod_id,id);
      msg4_air.rnti=0; msg4_wait_key=-1; pending_msg3_key=-1;
      __atomic_store_n(&confirmed_msg3_tx_reference,0,__ATOMIC_RELEASE);
      LOG_I(PHY,"MSG4_NO_TX_REARM rnti=%04x\n",id);
    } else direct4.ru_skip = direct4.rf_skip = direct4.skip;
    tried = true;
  }
  const int64_t end = b210_ra_clock(CLOCK_MONOTONIC);
  if (nr_b210_flush_direct4) nr_b210_flush_direct4(id);
  extern unsigned nr_b210_direct4_gate(void) __attribute__((weak));
  const unsigned gate = nr_b210_direct4_gate ? nr_b210_direct4_gate() : 0;
  LOG_I(PHY,"MSG4_DIRECT rnti=%04x crc_us=%ld budget_us=%ld target=%d lead_us=%ld crc_to_mac_us=%ld tx_us=%ld tried=%d mac_gate=%u\n",
        id,(long)direct4.crc_us,(long)direct4.budget_us,direct4.target,(long)lead,(long)(after_mac-direct4.crc_us),(long)(end-after_mac),tried,gate);
  if (tried)
    LOG_I(PHY,"MSG4_READY_SPAN rnti=%04x slots=%d io_us=%ld front_us=%ld l1_us=%ld other_us=%ld\n",id,ready_span.slots,(long)ready_span.duration[1],(long)ready_span.duration[2],(long)ready_span.duration[3],(long)ready_span.duration[0]);
  direct4.rnti = 0;
}

static void dispatch_ready_msg3(processingData_L1tx_t *tx)
{
  const int64_t confirmed = nr_b210_confirmed_msg3_tick();
  if (!early_grant.tick && confirmed > 0 && confirmed != decoded_grant_tick && staged_msg3.valid &&
      nr_b210_current_msg3(staged_msg3.key / 20, staged_msg3.key % 20) &&
      staged_msg3.pdu.rnti == __atomic_load_n(&confirmed_msg3_rnti, __ATOMIC_ACQUIRE)) {
    const NR_DL_FRAME_PARMS *fp = &tx->gNB->frame_parms;
    if (fp->nb_antennas_rx == 1 && fp->N_RB_UL == 24 && fp->ofdm_symbol_size == 512 &&
        fp->symbols_per_slot == 14 && fp->numerology_index == 1) {
      early_grant.key = staged_msg3.key;
      early_grant.rnti = staged_msg3.pdu.rnti;
      early_grant.armed_us = rar_now_us();
      early_grant.first_poll_us = 0;
      early_grant.polls = 0;
      early_grant.tick = confirmed;
      staged_msg3.direct = true;
    }
  }
  const int64_t tick = early_grant.tick;
  if (!tick) return;
  int64_t poll = rar_now_us();
  if (!early_grant.polls++) early_grant.first_poll_us = poll;
  const int frame = early_grant.key / 20, slot = early_grant.key % 20;
  const int distance = (early_grant.key - (tx->frame_rx * 20 + tx->slot_rx) + 20480) % 20480;
  if ((!distance && !staged_msg3.direct) || distance > (staged_msg3.direct ? 96 : 18) || !nr_b210_current_msg3(frame, slot) || tick != nr_b210_confirmed_msg3_tick()) {
    early_grant.tick = 0;
    return;
  }
  PHY_VARS_gNB *gNB = tx->gNB;
  for (int n = 1; n < distance; n++) {
    const int intervening = (early_grant.key - n + 20480) % 20480;
    if (ul_grant_tag[intervening % 128] == intervening + 1) return;
  }
  static c16_t ready[14*512] __attribute__((aligned(32)));
  static c16_t saved[14*512] __attribute__((aligned(32)));
  bool phase_ready = false;
  extern bool nr_b210_copy_short_fft(int64_t,int,c16_t *);
  const bool short_ready = staged_msg3.direct && staged_msg3.valid && staged_msg3.key == early_grant.key &&
                           staged_msg3.pdu.rnti == early_grant.rnti && staged_msg3.pdu.start_symbol_index == 0 &&
                           staged_msg3.pdu.nr_of_symbols == 7 && nr_b210_is_short_grant(tick) && nr_b210_copy_short_fft(tick,slot,ready);
  if (short_ready) phase_ready = true;
  else if (!nr_b210_copy_grant_fft(tick, slot, ready, &phase_ready)) return;
  const size_t grid_bytes = short_ready ? 7 * 512 * sizeof(c16_t) : sizeof(ready);
  NR_gNB_PUSCH_job_t job;
  if (staged_msg3.direct) {
    if (!staged_msg3.valid || staged_msg3.key != early_grant.key || staged_msg3.pdu.rnti != early_grant.rnti) return;
    /* Drop only work older than the RU's current slot. The matching PUSCH
     * may already have been enqueued through the normal UL_TTI path. */
    nr_b210_drop_past_pusch(gNB, tx->frame_rx, tx->slot_rx);
    if (atomic_load_explicit(&gNB->pusch_queue.read_idx, memory_order_acquire) ==
        atomic_load_explicit(&gNB->pusch_queue.write_idx, memory_order_acquire))
      nr_fill_ulsch(gNB, frame, slot, &staged_msg3.pdu, 0, 1);
  }
  if (!nr_b210_take_msg3_job(gNB, frame, slot, early_grant.rnti, &job)) return;
  early_grant.tick = 0;
  const int64_t begin = rar_now_us();
  c16_t *grid = gNB->common_vars.rxdataF[0] + (slot % RU_RX_SLOT_DEPTH) * 14 * 512;
  memcpy(saved,grid,grid_bytes);
  memcpy(grid,ready,grid_bytes);
  if (!phase_ready) {
    /* This isolated job demodulates only the one contiguous PUSCH. Include
     * five guard PRBs for channel-estimation/vector tails. The full live
     * grid is restored below before any other consumer runs. */
    const nfapi_nr_pusch_pdu_t *pdu=&staged_msg3.pdu;
    const int rb=staged_msg3.direct && pdu->rnti==early_grant.rnti && pdu->rb_size==3 &&
                 !pdu->rb_start && !pdu->bwp_start && !pdu->frequency_hopping && pdu->resource_alloc==1 ? 8 : 0;
    rotate_ul_slot(gNB,slot,tick,rb);
  }
  int64_t rotated = rar_now_us();
  int64_t cpu_before = b210_ra_clock(CLOCK_THREAD_CPUTIME_ID);
  static NR_UL_IND_t ind;
  ind.frame = frame; ind.slot = slot; ind.module_id = gNB->Mod_id; ind.phy_id = gNB->CC_id;
  ind.rach_ind.number_of_pdus = 0;
  nr_b210_receive_msg3_job(gNB, frame, slot, &ind, &job);
  memcpy(grid,saved,grid_bytes);
  const int counts = ind.crc_ind.number_crcs;
  const int ok = counts == 1 && ind.crc_ind.crc_list[0].tb_crc_status == 0;
  const int64_t phy_done = rar_now_us();
  int64_t cpu_after = b210_ra_clock(CLOCK_THREAD_CPUTIME_ID);
  if (ok) plan_direct4(tx, early_grant.rnti, early_grant.key, tick);
  else if (counts == 1 && getenv("OAI_B210_MSG4_DIRECT")) {
    extern void nr_b210_failed_capture(int, uint16_t, int, int) __attribute__((weak));
    if (nr_b210_failed_capture) nr_b210_failed_capture(gNB->Mod_id,early_grant.rnti,frame,slot);
  }
  gNB->if_inst->NR_UL_indication(&ind);
  decoded_grant_tick = tick;
  if (staged_msg3.direct) {
    direct_consumed.tick = tick;
    direct_consumed.key = early_grant.key;
    direct_consumed.rnti = early_grant.rnti;
  }
    if (ok) submit_decoded_msg4(tx);
LOG_I(PHY, "MSG3_SOURCE phase=%d rnti=%04x tick=%ld staged=%d made_us=%ld rotated_us=%ld phy_done_us=%ld receiver_cpu_us=%ld\n",
        phase_ready,early_grant.rnti, (long)tick, staged_msg3.direct, (long)staged_msg3.prepared_us, (long)rotated,
        (long)phy_done, (long)(cpu_after-cpu_before));
  LOG_I(PHY, "MSG3_POLL tick=%ld rnti=%04x armed_us=%ld first_poll_us=%ld poll_us=%ld polls=%u start_us=%ld\n",
        (long)tick,early_grant.rnti,(long)early_grant.armed_us,(long)early_grant.first_poll_us,(long)poll,early_grant.polls,(long)begin);
  LOG_I(PHY,"MSG3_DISPATCH rx=%d.%d grant=%d.%d rnti=%04x tick=%ld ahead=%d crc_count=%d crc_ok=%d start_us=%ld phy_done_us=%ld mac_done_us=%ld\n",
        tx->frame_rx,tx->slot_rx,frame,slot,early_grant.rnti,(long)tick,distance,counts,ok,(long)begin,(long)phy_done,(long)rar_now_us());
}

void nr_run_inline_slot(processingData_L1tx_t *tx)
{
  const bool acquire = nr_b210_calendar_live() && nr_b210_prach_only() && (prach_end || (nr_b210_rx_valid() && (tx->frame_rx & 1))) && tx->slot_rx == 19;
  processingData_L1_t rx = {.gNB = tx->gNB, .frame_rx = tx->frame_rx, .slot_rx = tx->slot_rx, .timestamp_tx = tx->timestamp_tx};
  RU_t *ru = tx->gNB->RU_list[0];
  const bool reserve = acquire && ru && ru->rfdevice.type == USRP_B200_DEV && ru->rfdevice.openair0_cfg;
  bool advanced = ahead_frame >= 0 && tx->frame_rx == ahead_frame && tx->slot_rx == 19;
  if (ahead_frame >= 0 && !advanced) finish_plan(tx->gNB->Mod_id);
  if (reserve && !advanced) {
    const openair0_config_t *cfg = ru->rfdevice.openair0_cfg;
    const int64_t slot_tick = tx->timestamp_tx + ru->ts_offset - cfg->command_line_sample_advance - cfg->tx_sample_advance;
    __atomic_store_n(&reserved_rar_tick, slot_tick, __ATOMIC_RELEASE);
  }
  dispatch_ready_msg3(tx);
  if (direct4.ru_skip) return;
  const bool msg3_first = nr_b210_current_msg3(tx->frame_rx,tx->slot_rx);
  if (acquire || msg3_first) rx_func(&rx, false, tx);
  if (direct4.ru_skip) return;
  if (!advanced && reserve && nr_b210_prach_only())
    __atomic_store_n(&reserved_rar_tick, 0, __ATOMIC_RELEASE);
  if (advanced) finish_plan(tx->gNB->Mod_id);
  else tx_func(tx, true);
  if (reserve) __atomic_store_n(&reserved_rar_tick, 0, __ATOMIC_RELEASE);
  dispatch_ready_msg3(tx);
  if (direct4.ru_skip) return;
  if (!acquire && !msg3_first) rx_func(&rx, false, tx);
  if (msg3_first) __atomic_store_n(&confirmed_msg3_key,0,__ATOMIC_RELEASE);
  const int rx_key = tx->frame_rx * 20 + tx->slot_rx;
  if (pending_msg3_key == rx_key) pending_msg3_key = -1;
  if (ul_grant_tag[rx_key % 128] == rx_key + 1) ul_grant_tag[rx_key % 128] = 0;
  dispatch_ready_msg3(tx);
  if (direct4.ru_skip) return;
  prepare_next_rar(tx,ru);
}

void *L1_rx_thread(void *arg) 
{
  PHY_VARS_gNB *gNB = (PHY_VARS_gNB*)arg;

  while (oai_exit == 0) {
     notifiedFIFO_elt_t *res = pullNotifiedFIFO(&gNB->resp_L1);
     if (res == NULL)
       break;
     processingData_L1_t *info = (processingData_L1_t *)NotifiedFifoData(res);
     int slot_type = nr_slot_select(&gNB->gNB_config, info->frame_rx, info->slot_rx);
     START_MEAS_FULL_SLOT(&gNB->l1_rx_proc, slot_type, NR_UPLINK_SLOT);
     rx_func(info, true, NULL);
     STOP_MEAS_FULL_SLOT(&gNB->l1_rx_proc, slot_type, NR_UPLINK_SLOT);
     delNotifiedFIFO_elt(res);
  }
  return NULL;
}
// Added for URLLC, requires MAC scheduling to be split from UL indication
void *L1_tx_thread(void *arg) {
  PHY_VARS_gNB *gNB = (PHY_VARS_gNB*)arg;

  while (oai_exit == 0) {
     notifiedFIFO_elt_t *res = pullNotifiedFIFO(&gNB->L1_tx_out);
     if (res == NULL) // stopping condition, happens only when queue is freed
       break;
     processingData_L1tx_t *info = (processingData_L1tx_t *)NotifiedFifoData(res);
     int slot_type = nr_slot_select(&gNB->gNB_config, info->frame, info->slot);
     START_MEAS_FULL_SLOT(&gNB->l1_tx_proc, slot_type, NR_DOWNLINK_SLOT);
     tx_func(info, false);
     STOP_MEAS_FULL_SLOT(&gNB->l1_tx_proc, slot_type, NR_DOWNLINK_SLOT);
     delNotifiedFIFO_elt(res);
  }
  return NULL;
}

static void rx_func(processingData_L1_t *info, bool signal_completion, processingData_L1tx_t *inline_tx)
{
  PHY_VARS_gNB *gNB = info->gNB;
  int frame_rx = info->frame_rx;
  int slot_rx = info->slot_rx;
  nfapi_nr_config_request_scf_t *cfg = &gNB->gNB_config;

  T(T_GNB_PHY_UL_TICK, T_INT(gNB->Mod_id), T_INT(frame_rx), T_INT(slot_rx));

  // RX processing
  int rx_slot_type = nr_slot_select(cfg, frame_rx, slot_rx);
  if (rx_slot_type == NR_UPLINK_SLOT || rx_slot_type == NR_MIXED_SLOT) {
    LOG_D(NR_PHY, "%d.%d Starting RX processing\n", frame_rx, slot_rx);

    // UE-specific RX processing for subframe n
    // Intentionally not zero-initialized: each indication fills only its used PDUs.
    NR_UL_IND_t UL_INFO;
    UL_INFO.frame = frame_rx;
    UL_INFO.slot = slot_rx;
    UL_INFO.module_id = gNB->Mod_id;
    UL_INFO.phy_id = gNB->CC_id;
    // Do PRACH RU processing
    UL_INFO.rach_ind.header.transmit_timestamp = 0;
    UL_INFO.rach_ind.pdu_list = UL_INFO.prach_pdu_indication_list;
    UL_INFO.rach_ind.number_of_pdus = 0;
    // even if processing is late, we might collect all PRACH
    // the last PRACH's frame/slot is when all UE's appear to have accessed
    prach_item_t p;
    while (spsc_q_get(&gNB->prach_l1rx_queue, &p, sizeof(p)))
      L1_nr_prach_procedures(gNB, &p, &UL_INFO.rach_ind);

    if (!UL_INFO.rach_ind.number_of_pdus && nr_b210_idle_ul(frame_rx, slot_rx)) {
      if (inline_tx && nr_b210_connected_rnti()) {
        extern void nr_b210_drop_elapsed_ul(PHY_VARS_gNB *,int,int);
        nr_b210_drop_elapsed_ul(gNB,frame_rx,slot_rx);
      }
      goto rx_complete;
    }
    if (nr_b210_prach_only() || prach_end || nr_b210_idle_ul(frame_rx, slot_rx)) {
      if (!UL_INFO.rach_ind.number_of_pdus) goto rx_complete;
      nr_b210_set_prach_only(false);
      // No UE-specific UL was scheduled during acquisition. Deliver the RACH
      // now, without measuring interference on an unpopulated frequency grid.
      UL_INFO.rx_ind = (nfapi_nr_rx_data_indication_t){0};
      UL_INFO.crc_ind = (nfapi_nr_crc_indication_t){0};
      UL_INFO.uci_ind = (nfapi_nr_uci_indication_t){0};
      UL_INFO.srs_ind = (nfapi_nr_srs_indication_t){0};
      UL_INFO.srs_toa_vendor_ext_ind.num_ta = 0;
      gNB->if_inst->NR_UL_indication(&UL_INFO);
      goto rx_complete;
    }
    // apply the rx signal rotation here
    rotate_ul_slot(gNB, slot_rx, 0, 0);

    // Call PHY Rx signal procedures
    phy_procedures_gNB_uespec_RX(gNB, frame_rx, slot_rx, &UL_INFO);

    // The inline RU may reach the real grant before the asynchronous FFT is published.
    // Consume the ordinary PHY result once and give it the same hardware deadline.
    bool direct_ok = false;
    const int key = frame_rx * 20 + slot_rx;
    if (inline_tx && getenv("OAI_B210_MSG4_DIRECT") && nr_b210_current_msg3(frame_rx,slot_rx)
        && UL_INFO.crc_ind.number_crcs == 1) {
      const int64_t tick = nr_b210_confirmed_msg3_tick();
      const unsigned rnti = UL_INFO.crc_ind.crc_list[0].rnti;
      if (tick > 0 && tick != decoded_grant_tick && rnti == __atomic_load_n(&confirmed_msg3_rnti,__ATOMIC_ACQUIRE)) {
        decoded_grant_tick = tick;
        early_grant.tick = 0;
        direct_consumed.tick = tick;
        direct_consumed.key = key;
        direct_consumed.rnti = rnti;
        direct_ok = UL_INFO.crc_ind.crc_list[0].tb_crc_status == 0;
        if (direct_ok) plan_direct4(inline_tx,rnti,key,tick);
      }
    }
    // Call the scheduler
    START_MEAS_FULL_SLOT(&gNB->ul_indication_stats, rx_slot_type, NR_UPLINK_SLOT);
    gNB->if_inst->NR_UL_indication(&UL_INFO);
    if (direct_ok) submit_decoded_msg4(inline_tx);
    STOP_MEAS_FULL_SLOT(&gNB->ul_indication_stats, rx_slot_type, NR_UPLINK_SLOT);

  rx_complete:
  if (nr_b210_feedback_tick(frame_rx,slot_rx,0)) feedback4.tick = 0;
  if (!signal_completion)
      return;
    // Signal the ru_thread on completion of using rxdataF in this slot
    notifiedFIFO_elt_t *res = newNotifiedFIFO_elt(sizeof(processingData_L1_t), 0, &gNB->L1_rx_out, NULL);
    processingData_L1_t *syncMsg = NotifiedFifoData(res);
    syncMsg->gNB = gNB;
    syncMsg->frame_rx = frame_rx;
    syncMsg->slot_rx = slot_rx;
    res->key = slot_rx;
    LOG_D(NR_PHY, "Signaling completion for %d.%d (mod_slot %d) on L1_rx_out\n", frame_rx, slot_rx, slot_rx % RU_RX_SLOT_DEPTH);
    pushNotifiedFIFO(&gNB->L1_rx_out, res);
  }

}

static void nrL1_stats_init_sorted_list(PHY_VARS_gNB *gNB, RU_t *ru, unsigned int size)
{
  init_sorted_list_meas(&gNB->l1_tx_proc, size);
  init_sorted_list_meas(&gNB->l1_rx_proc, size);
  init_sorted_list_meas(&gNB->phy_proc_tx, size);
  init_sorted_list_meas(&gNB->gnb_tx_procedures_stats, size);
  init_sorted_list_meas(&gNB->ru_tx_func_stats, size);
  init_sorted_list_meas(&gNB->dlsch_encoding_stats, size);
  init_sorted_list_meas(&gNB->dlsch_ldpc_encode_stats, size);
  init_sorted_list_meas(&gNB->dlsch_scrambling_stats, size);
  init_sorted_list_meas(&gNB->dlsch_modulation_stats, size);
  init_sorted_list_meas(&gNB->dlsch_pdsch_generation_stats, size);
  init_sorted_list_meas(&gNB->phy_proc_rx, size);
  init_sorted_list_meas(&gNB->pucch01_proc_rx, size);
  init_sorted_list_meas(&gNB->pucch23_proc_rx, size);
  init_sorted_list_meas(&gNB->ulsch_decoding_stats, size);
  init_sorted_list_meas(&gNB->ts_ldpc_decode, size);
  init_sorted_list_meas(&gNB->ul_indication_stats, size);
  init_sorted_list_meas(&gNB->slot_indication_stats, size);
  init_sorted_list_meas(&gNB->rx_pusch_stats, size);
  init_sorted_list_meas(&gNB->rx_prach, size);
  if (ru->feprx) {
    init_sorted_list_meas(&ru->ofdm_demod_stats, size);
  }
  if (ru->feptx_prec) {
    init_sorted_list_meas(&ru->precoding_stats, size);
  }
  if (ru->feptx_ofdm) {
    init_sorted_list_meas(&ru->txdataF_copy_stats, size);
    init_sorted_list_meas(&ru->ofdm_mod_stats, size);
    init_sorted_list_meas(&ru->ofdm_total_stats, size);
  }
  init_sorted_list_meas(&ru->tx_fhaul, size);
}

static void nrL1_stats_free_sorted_list(PHY_VARS_gNB *gNB, RU_t *ru)
{
  free_sorted_list_meas(&gNB->l1_tx_proc);
  free_sorted_list_meas(&gNB->l1_rx_proc);
  free_sorted_list_meas(&gNB->phy_proc_tx);
  free_sorted_list_meas(&gNB->gnb_tx_procedures_stats);
  free_sorted_list_meas(&gNB->ru_tx_func_stats);
  free_sorted_list_meas(&gNB->dlsch_encoding_stats);
  free_sorted_list_meas(&gNB->dlsch_ldpc_encode_stats);
  free_sorted_list_meas(&gNB->dlsch_scrambling_stats);
  free_sorted_list_meas(&gNB->dlsch_modulation_stats);
  free_sorted_list_meas(&gNB->dlsch_pdsch_generation_stats);
  free_sorted_list_meas(&gNB->phy_proc_rx);
  free_sorted_list_meas(&gNB->pucch01_proc_rx);
  free_sorted_list_meas(&gNB->pucch23_proc_rx);
  free_sorted_list_meas(&gNB->ulsch_decoding_stats);
  free_sorted_list_meas(&gNB->ts_ldpc_decode);
  free_sorted_list_meas(&gNB->ul_indication_stats);
  free_sorted_list_meas(&gNB->slot_indication_stats);
  free_sorted_list_meas(&gNB->rx_pusch_stats);
  free_sorted_list_meas(&gNB->rx_prach);
  if (ru->feprx) {
    free_sorted_list_meas(&ru->ofdm_demod_stats);
  }
  if (ru->feptx_prec) {
    free_sorted_list_meas(&ru->precoding_stats);
  }
  if (ru->feptx_ofdm) {
    free_sorted_list_meas(&ru->txdataF_copy_stats);
    free_sorted_list_meas(&ru->ofdm_mod_stats);
    free_sorted_list_meas(&ru->ofdm_total_stats);
    free_sorted_list_meas(&ru->txdataF_copy_stats);
  }
  free_sorted_list_meas(&ru->tx_fhaul);
}

static void nrL1_stats_reset(PHY_VARS_gNB *gNB, RU_t *ru)
{
  reset_meas(&gNB->l1_tx_proc);
  reset_meas(&gNB->l1_rx_proc);
  reset_meas(&gNB->phy_proc_tx);
  reset_meas(&gNB->gnb_tx_procedures_stats);
  reset_meas(&gNB->ru_tx_func_stats);
  reset_meas(&gNB->dlsch_encoding_stats);
  reset_meas(&gNB->dlsch_ldpc_encode_stats);
  reset_meas(&gNB->dlsch_scrambling_stats);
  reset_meas(&gNB->dlsch_modulation_stats);
  reset_meas(&gNB->dlsch_resource_mapping_stats);
  reset_meas(&gNB->dlsch_pdsch_generation_stats);
  reset_meas(&gNB->phy_proc_rx);
  reset_meas(&gNB->pucch01_proc_rx);
  reset_meas(&gNB->pucch23_proc_rx);
  reset_meas(&gNB->ulsch_decoding_stats);
  reset_meas(&gNB->ts_ldpc_decode);
  reset_meas(&gNB->ul_indication_stats);
  reset_meas(&gNB->slot_indication_stats);
  reset_meas(&gNB->rx_pusch_stats);
  reset_meas(&gNB->rx_prach);
  if (ru->feprx) {
    reset_meas(&ru->ofdm_demod_stats);
  }
  if (ru->feptx_prec) {
    reset_meas(&ru->precoding_stats);
  }
  if (ru->feptx_ofdm) {
    reset_meas(&ru->txdataF_copy_stats);
    reset_meas(&ru->ofdm_mod_stats);
    reset_meas(&ru->ofdm_total_stats);
    reset_meas(&ru->txdataF_copy_stats);
  }
  reset_meas(&ru->tx_fhaul);
}

static size_t dump_L1_meas_stats(PHY_VARS_gNB *gNB, RU_t *ru, char *output, size_t outputlen) {
  const char *begin = output;
  const char *end = output + outputlen;
  output += print_meas_log_header(NULL, NULL, output, end - output, cpu_meas_enabled);
  output += print_meas_log(&gNB->l1_tx_proc, "L1 Tx job", NULL, NULL, output, end - output);
  output += print_meas_log(&gNB->l1_rx_proc, "L1 Rx job", NULL, NULL, output, end - output);
  output += print_meas_log(&gNB->phy_proc_tx, "L1 Tx processing", NULL, NULL, output, end - output);
  output += print_meas_log(&gNB->gnb_tx_procedures_stats,
                           "L1 gNB TX procedures",
                           NULL,
                           NULL,
                           output,
                           end - output);

  output += print_meas_log(&gNB->ru_tx_func_stats,
                           "L1 RU TX function",
                           NULL,
                           NULL,
                           output,
                           end - output);
  output += print_meas_log(&gNB->dlsch_encoding_stats, "DLSCH encoding", NULL, NULL, output, end - output);
  output += print_meas_log(&gNB->dlsch_ldpc_encode_stats, "LDPC encoding", NULL, NULL, output, end - output);
  output += print_meas_log(&gNB->dlsch_scrambling_stats, "DLSCH scrambling", NULL, NULL, output, end-output);
  output += print_meas_log(&gNB->dlsch_modulation_stats, "DLSCH modulation", NULL, NULL, output, end - output);
  output += print_meas_log(&gNB->dlsch_pdsch_generation_stats, "PDSCH generation", NULL, NULL, output, end - output);
  output += print_meas_log(&gNB->phy_proc_rx, "L1 Rx processing", NULL, NULL, output, end - output);
  output += print_meas_log(&gNB->pucch01_proc_rx, "PUCCH01 reception", NULL, NULL, output, end - output);
  output += print_meas_log(&gNB->pucch23_proc_rx, "PUCCH23 reception", NULL, NULL, output, end - output);
  output += print_meas_log(&gNB->ulsch_decoding_stats, "ULSCH decoding", NULL, NULL, output, end - output);
  output += print_meas_log(&gNB->ts_ldpc_decode, "UL segments decoding", NULL, NULL, output, end - output);
  output += print_meas_log(&gNB->ul_indication_stats, "UL Indication", NULL, NULL, output, end - output);
  output += print_meas_log(&gNB->slot_indication_stats, "Slot Indication", NULL, NULL, output, end - output);
  output += print_meas_log(&gNB->rx_pusch_stats, "PUSCH inner-receiver", NULL, NULL, output, end - output);
  output += print_meas_log(&gNB->rx_prach, "PRACH RX", NULL, NULL, output, end - output);
  if (ru->feprx) {
    output += print_meas_log(&ru->ofdm_demod_stats, "feprx", NULL, NULL, output, end - output);
  }

  bool full_slot = ru->half_slot_parallelization == 0;
  if (ru->feptx_prec) {
    output += print_meas_log(&ru->precoding_stats,
                             full_slot ? "feptx_prec (per port)" : "feptx_prec (per port, half_slot)",
                             NULL,
                             NULL,
                             output,
                             end - output);
  }

  if (ru->feptx_ofdm) {
    output += print_meas_log(&ru->txdataF_copy_stats,"txdataF_copy",NULL,NULL, output, end - output);
    output += print_meas_log(&ru->ofdm_mod_stats,
                             full_slot ? "feptx_ofdm (per port)" : "feptx_ofdm (per port, half_slot)",
                             NULL,
                             NULL,
                             output,
                             end - output);
    output += print_meas_log(&ru->ofdm_total_stats,"feptx_total",NULL,NULL, output, end - output);
    output += print_meas_log(&ru->txdataF_copy_stats, "txdataF_copy", NULL, NULL, output, end - output);
  }

  output += print_meas_log(&ru->tx_fhaul,"tx_fhaul",NULL,NULL, output, end - output);

  if (cpu_meas_enabled == TIME_STATS_ADVANCED_MODE) {
    nrL1_stats_reset(gNB, ru);
  }
  return output - begin;
}

#define SORTED_LIST_SIZE 2048
void *nrL1_stats_thread(void *param) {
  PHY_VARS_gNB     *gNB      = (PHY_VARS_gNB *)param;
  RU_t *ru = RC.ru[0];
  char output[L1STATSSTRLEN];
  memset(output,0,L1STATSSTRLEN);
  wait_sync("L1_stats_thread");
  FILE *fd=fopen("nrL1_stats.log","w");
  if (!fd) {
    LOG_W(NR_PHY, "Cannot open nrL1_stats.log: %d, %s\n", errno, strerror(errno));
    return NULL;
  }

  if (cpu_meas_enabled == TIME_STATS_ADVANCED_MODE) {
    nrL1_stats_init_sorted_list(gNB, ru, SORTED_LIST_SIZE);
  }

  nrL1_stats_reset(gNB, ru);

  while (!oai_exit) {
    sleep(1);
    if (ftruncate(fileno(fd), 0) != 0 || fseek(fd, 0, SEEK_SET) != 0) {
      LOG_E(NR_MAC, "error while writing nrL1_stats.log: %d, %s\n", errno, strerror(errno));
      break;
    }
    dump_nr_I0_stats(fd,gNB);
    dump_pdsch_stats(fd,gNB);
    dump_pusch_stats(fd,gNB);
    dump_L1_meas_stats(gNB, ru, output, L1STATSSTRLEN);
    fprintf(fd,"%s\n",output);
    fflush(fd);
  }

  if (cpu_meas_enabled == TIME_STATS_ADVANCED_MODE) {
    nrL1_stats_free_sorted_list(gNB, ru);
  }

  fclose(fd);
  return(NULL);
}

void init_gNB_Tpool(int inst)
{
  AssertFatal(NFAPI_MODE == NFAPI_MODE_PNF || NFAPI_MODE == NFAPI_MONOLITHIC,
              "illegal NFAPI_MODE %d (%s): it cannot have an L1\n",
              NFAPI_MODE,
              nfapi_get_strmode());

  PHY_VARS_gNB *gNB;
  gNB = RC.gNB[inst];
  gNB_L1_proc_t *proc = &gNB->proc;
  // ULSCH decoding threadpool
  initTpool(get_softmodem_params()->threadPoolConfig, &gNB->threadPool, cpumeas(CPUMEAS_GETSTATE));

  // L1 RX result FIFO
  initNotifiedFIFO(&gNB->resp_L1);
  // L1 TX result FIFO
  initNotifiedFIFO(&gNB->L1_tx_out);
  initNotifiedFIFO(&gNB->L1_rx_out);

  // create the RX thread responsible for RX processing start event (resp_L1 msg queue), then launch rx_func()
  threadCreate(&gNB->L1_rx_thread, L1_rx_thread, (void *)gNB, "L1_rx_thread", gNB->L1_rx_thread_core, OAI_PRIORITY_RT_MAX);
  // create the TX thread responsible for TX processing start event (L1_tx_out msg queue), then launch tx_func()
  threadCreate(&gNB->L1_tx_thread, L1_tx_thread, (void *)gNB, "L1_tx_thread", gNB->L1_tx_thread_core, OAI_PRIORITY_RT_MAX);

  if (!IS_SOFTMODEM_NOSTATS)
    threadCreate(&proc->L1_stats_thread, nrL1_stats_thread, (void *)gNB, "L1_stats", -1, OAI_PRIORITY_RT_LOW);
}

void term_gNB_Tpool(int inst) {
  PHY_VARS_gNB *gNB = RC.gNB[inst];
  abortNotifiedFIFO(&gNB->resp_L1);
  pthread_join(gNB->L1_rx_thread, NULL);
  abortNotifiedFIFO(&gNB->L1_tx_out);
  pthread_join(gNB->L1_tx_thread, NULL);

  abortTpool(&gNB->threadPool);
  abortNotifiedFIFO(&gNB->L1_rx_out);

  gNB_L1_proc_t *proc = &gNB->proc;
  pthread_join(proc->L1_stats_thread, NULL);
}

/// eNB kept in function name for nffapi calls, TO FIX
void init_eNB_afterRU(void)
{
  for (int inst = 0; inst < RC.nb_nr_L1_inst; inst++) {
    PHY_VARS_gNB *gNB = RC.gNB[inst];
    phy_init_nr_gNB(gNB);
  if (getenv("OAI_B210_MSG4_AIR")) {
    extern void nr_verify_short_waveform(const NR_DL_FRAME_PARMS *);
    nr_verify_short_waveform(&gNB->frame_parms);
    extern void nr_b210_prime_msg4_pilots(int);
    nr_b210_prime_msg4_pilots(gNB->gNB_config.cell_config.phy_cell_id.value);
    extern void nr_b210_prime_pdcch_dmrs(int);
    nr_b210_prime_pdcch_dmrs(gNB->gNB_config.cell_config.phy_cell_id.value);
  }


    // map antennas and PRACH signals to gNB RX
    if (0) AssertFatal(gNB->num_RU>0,"Number of RU attached to gNB %d is zero\n",gNB->Mod_id);

    LOG_D(NR_PHY, "Mapping RX ports from %d RUs to gNB %d\n", gNB->num_RU, gNB->Mod_id);
    int aa = 0;
    for (int ru_id = 0; ru_id < gNB->num_RU; ru_id++) {
      AssertFatal(gNB->RU_list[ru_id]->common.rxdataF != NULL, "RU %d : common.rxdataF is NULL\n", gNB->RU_list[ru_id]->idx);
      for (int i = 0; i < gNB->RU_list[ru_id]->nb_rx; aa++, i++) {
        LOG_I(PHY, "Attaching RU %d antenna %d to gNB antenna %d\n", gNB->RU_list[ru_id]->idx, i, aa);
        gNB->common_vars.rxdataF[aa] = (c16_t *)gNB->RU_list[ru_id]->common.rxdataF[i];
      }
    }
    /* TODO: review this code, there is something wrong.
     * In monolithic mode, we come here with nb_antennas_rx == 0
     * (not tested in other modes).
     */
    //init_precoding_weights(RC.gNB[inst]);
    init_gNB_Tpool(inst);
    if (getenv("OAI_B210_MSG4_AIR")) {
      extern void nr_prepare_short_msg4(PHY_VARS_gNB *);
      nr_prepare_short_msg4(gNB);
    }
  }
}

/**
 * @brief Initialize gNB struct in RAN context
 */
void init_gNB()
{
  LOG_I(NR_PHY, "Initializing gNB RAN context: RC.nb_nr_L1_inst = %d \n", RC.nb_nr_L1_inst);
  if (RC.gNB == NULL) {
    RC.gNB = (PHY_VARS_gNB **)calloc_or_fail(RC.nb_nr_L1_inst, sizeof(PHY_VARS_gNB *));
    LOG_D(NR_PHY, "gNB L1 structure RC.gNB allocated @ %p\n", RC.gNB);
  }

  for (int inst = 0; inst < RC.nb_nr_L1_inst; inst++) {
    // Allocate L1 instance
    if (RC.gNB[inst] == NULL) {
      RC.gNB[inst] = (PHY_VARS_gNB *)calloc_or_fail(1, sizeof(PHY_VARS_gNB));
      LOG_D(NR_PHY, "[nr-gnb.c] gNB structure RC.gNB[%d] allocated @ %p\n", inst, RC.gNB[inst]);
    }
    PHY_VARS_gNB *gNB = RC.gNB[inst];
    LOG_D(NR_PHY, "Initializing gNB %d\n", inst);

    // Init module ID
    gNB->Mod_id = inst;

    // Register MAC interface module
    AssertFatal((gNB->if_inst = NR_IF_Module_init(inst)) != NULL, "Cannot register interface");

    LOG_I(NR_PHY, "Registered with MAC interface module (%p)\n", gNB->if_inst);
    gNB->if_inst->NR_PHY_config_req = nr_phy_config_request;

    gNB->prach_energy_counter = 0;
    gNB->chest_time = get_softmodem_params()->chest_time;
    gNB->chest_freq = get_softmodem_params()->chest_freq;
  }
}

void stop_gNB(int nb_inst) {
  for (int inst=0; inst<nb_inst; inst++) {
    LOG_I(PHY,"Killing gNB %d processing threads\n",inst);
    term_gNB_Tpool(inst);
  }
}
