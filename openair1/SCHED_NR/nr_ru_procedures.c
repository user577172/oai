/*
 * SPDX-License-Identifier: LicenseRef-CSSL-1.0
 */

/*!
 * \brief Implementation of RU procedures
 */

#include "PHY/defs_gNB.h"
#include "common/platform_types.h"
#include "nr/nr_common.h"
#include "sched_nr.h"
#include "PHY/MODULATION/phy_ofdm_mod.h"
#include "PHY/MODULATION/nr_modulation.h"
#include "openair1/PHY/defs_nr_common.h"
#include "common/utils/LOG/log.h"
#include "common/utils/system.h"

#include "T.h"

#include "assertions.h"

#include <time.h>

// RU OFDM Modulator gNodeB
// OFDM modulation core routine, generates a first_symbol to first_symbol+num_symbols on a particular slot and TX antenna port
void nr_feptx0(RU_t *ru, int tti_tx, int first_symbol, int num_symbols, int aa)
{
  NR_DL_FRAME_PARMS *fp = ru->nr_frame_parms;

  unsigned int slot_offset,slot_offsetF;
  int slot = tti_tx;

  if (aa == 0 && first_symbol == 0)
    start_meas(&ru->ofdm_mod_stats);
  slot_offset = get_samples_slot_timestamp(fp, slot);
  slot_offsetF = first_symbol * fp->ofdm_symbol_size;

  int abs_first_symbol = slot * fp->symbols_per_slot;

  for (int idx_sym = abs_first_symbol; idx_sym < abs_first_symbol + first_symbol; idx_sym++)
    slot_offset += (idx_sym % (0x7 << fp->numerology_index)) ? fp->nb_prefix_samples : fp->nb_prefix_samples0;

  slot_offset += fp->ofdm_symbol_size * first_symbol;

  LOG_D(PHY,
        "SFN/SF:RU:TX:%d/%d aa %d Generating slot %d (first_symbol %d num_symbols %d) slot_offset %d, slot_offsetF %d\n",
        ru->proc.frame_tx,
        ru->proc.tti_tx,
        aa,
        slot,
        first_symbol,
        num_symbols,
        slot_offset,
        slot_offsetF);
  
  if (fp->Ncp == 1) {
    PHY_ofdm_mod(&ru->common.txdataF_BF[aa][slot_offsetF],
                 (int*)&ru->common.txdata[aa][slot_offset],
                 fp->ofdm_symbol_size,
                 num_symbols,
                 fp->nb_prefix_samples,
                 CYCLIC_PREFIX);
  } else {
    if (fp->numerology_index != 0) {
      
      if (!(slot%(fp->slots_per_subframe/2))&&(first_symbol==0)) { // case where first symbol in slot has longer prefix
        PHY_ofdm_mod(&ru->common.txdataF_BF[aa][slot_offsetF],
                     (int*)&ru->common.txdata[aa][slot_offset],
                     fp->ofdm_symbol_size,
                     1,
                     fp->nb_prefix_samples0,
                     CYCLIC_PREFIX);

        PHY_ofdm_mod(&ru->common.txdataF_BF[aa][slot_offsetF+fp->ofdm_symbol_size],
                     (int*)&ru->common.txdata[aa][slot_offset+fp->nb_prefix_samples0+fp->ofdm_symbol_size],
                     fp->ofdm_symbol_size,
                     num_symbols-1,
                     fp->nb_prefix_samples,
                     CYCLIC_PREFIX);
      }
      else { // all symbols in slot have shorter prefix
        PHY_ofdm_mod(&ru->common.txdataF_BF[aa][slot_offsetF],
                     (int*)&ru->common.txdata[aa][slot_offset],
                     fp->ofdm_symbol_size,
                     num_symbols,
                     fp->nb_prefix_samples,
                     CYCLIC_PREFIX);
      }
    } // numerology_index!=0
    else { //numerology_index == 0
      for (int idx_sym = abs_first_symbol; idx_sym < abs_first_symbol+num_symbols; idx_sym++) {
        if (idx_sym % 0x7) {
          PHY_ofdm_mod(&ru->common.txdataF_BF[aa][slot_offsetF],
                       (int*)&ru->common.txdata[aa][slot_offset],
                       fp->ofdm_symbol_size,
                       1,
                       fp->nb_prefix_samples,
                       CYCLIC_PREFIX);
          slot_offset += fp->nb_prefix_samples+fp->ofdm_symbol_size;
          slot_offsetF += fp->ofdm_symbol_size;
        }
        else {
          PHY_ofdm_mod(&ru->common.txdataF_BF[aa][slot_offsetF],
                       (int*)&ru->common.txdata[aa][slot_offset],
                       fp->ofdm_symbol_size,
                       1,
                       fp->nb_prefix_samples0,
                       CYCLIC_PREFIX);
          slot_offset += fp->nb_prefix_samples0+fp->ofdm_symbol_size;
          slot_offsetF += fp->ofdm_symbol_size;
        }
      } // for(idx_symbol..
    } //  numerology 0
  }

  if (aa == 0 && first_symbol == 0)
    stop_meas(&ru->ofdm_mod_stats);
}

// RU FEP TX OFDM modulation, single-thread
void nr_feptx_ofdm(RU_t *ru,int frame_tx,int tti_tx)
{
  nfapi_nr_config_request_scf_t *cfg = &ru->gNB_list[0]->gNB_config;
  NR_DL_FRAME_PARMS *fp = ru->nr_frame_parms;

  unsigned int aa=0;
  int slot_sizeF = fp->ofdm_symbol_size * fp->symbols_per_slot;
  int slot = tti_tx;
  int *txdata = &ru->common.txdata[aa][get_samples_slot_timestamp(fp, slot)];

  if (nr_slot_select(cfg,frame_tx,slot) == NR_UPLINK_SLOT)
    return;

  nr_feptx0(ru, slot, 0, fp->symbols_per_slot, aa);

  LOG_D(PHY,
        "feptx_ofdm (TXPATH): frame %d, slot %d: txp (time %p) %d dB, txp (freq) %d dB\n",
        frame_tx,
        slot,
        txdata,
        dB_fixed(signal_energy((int32_t *)txdata, get_samples_per_slot(slot, fp))),
        dB_fixed(signal_energy_nodc((c16_t *)ru->common.txdataF_BF[aa], 2 * slot_sizeF)));
}

void nr_feptx_prec(RU_t *ru, int frame_tx, int slot_tx)
{
  PHY_VARS_gNB **gNB_list = ru->gNB_list;
  AssertFatal(ru->num_gNB == 1, "Cannot handle more than 1 gNB\n");
  PHY_VARS_gNB *gNB = gNB_list[0];
  nfapi_nr_config_request_scf_t *cfg = &ru->gNB_list[0]->gNB_config;
  NR_DL_FRAME_PARMS *fp = ru->nr_frame_parms;
  start_meas(&ru->precoding_stats);

  if (nr_slot_select(cfg,frame_tx,slot_tx) == NR_UPLINK_SLOT)
    return;

  // If there is no digital beamforming we just need to copy the data to RU
  if (ru->config.dbt_config.num_dig_beams == 0 || ru->gNB_list[0]->common_vars.analog_bf) {
    for (int i = 0; i < fp->nb_antennas_tx; ++i) {
      memcpy(ru->common.txdataF_BF[i], gNB->common_vars.txdataF[i], fp->samples_per_slot_wCP * sizeof(int32_t));
    }
  }  else {
    AssertFatal(false, "This needs to be fixed by using appropriate beams from config\n");
  }
  stop_meas(&ru->precoding_stats);
}

// core routine for FEP TX, called from threads in RU TX thread-pool 
// Single-antenna 30 kHz RAR: transform occupied symbols and explicitly zero every
// silent sample, including its CP. The mask is derived from the finished grid.
typedef struct {
  int count;
  c16_t grid[288];
  int32_t waveform[1024];
} rar_symbol_cache_t;

typedef struct {
  feptx_cmd_t transform;
  rar_symbol_cache_t *symbols;
} rar_waveform_job_t;

static _Thread_local struct { unsigned rnti; int slot, mask; } short_resources;
void nr_msg4_resource_mask(unsigned rnti, int slot, int control, int start, int count)
{
  short_resources.rnti=rnti; short_resources.slot=slot;
  short_resources.mask = ((1u<<control)-1) | (((1u<<count)-1)<<start);
}
/* Same-thread handoff to the USRP write callback. The fixed control region
 * starts at sample zero. Preserve the driver's trailing 128-sample guard. */
static _Thread_local struct { unsigned rnti; int count, window; } short_burst;
int nr_msg4_burst_samples(unsigned rnti,int count)
{
  if (!rnti || short_burst.rnti!=rnti || short_burst.count!=count) return 0;
  short_burst.rnti=0;
  return short_burst.window;
}
static const NR_DL_FRAME_PARMS *validated_short_frame;
static inline void mod_short_symbol(const c16_t *grid, c16_t *shifted, int cp, int32_t *out)
{
  fftshift_inverse(grid,shifted,288,512);
  PHY_ofdm_mod((const int *)shifted,out,512,1,cp,CYCLIC_PREFIX);
}
void nr_verify_short_waveform(const NR_DL_FRAME_PARMS *fp)
{
  if (fp->N_RB_DL!=24 || fp->ofdm_symbol_size!=512 || fp->numerology_index!=1 || fp->Ncp ||
      fp->symbols_per_slot!=14 || fp->nb_prefix_samples0>88 || fp->nb_prefix_samples>88) return;
  struct work { c16_t grid[14][512], shifted[14][512]; int32_t full[8400], sparse[8400]; };
  struct work *w = malloc_or_fail(sizeof(*w));
  memset(w,0,sizeof(*w));
  for (int s=0; s<14; ++s) {
    for (int k=0; k<288 && (s%3!=2); ++k) w->grid[s][k]=(c16_t){(k*31+s)%4096-2048,(k*71+s)%4096-2048};
    fftshift_inverse(w->grid[s],w->shifted[s],288,512);
  }
  PHY_ofdm_mod((int *)w->shifted[0],w->full,512,1,fp->nb_prefix_samples0,CYCLIC_PREFIX);
  PHY_ofdm_mod((int *)w->shifted[1],w->full+512+fp->nb_prefix_samples0,512,13,fp->nb_prefix_samples,CYCLIC_PREFIX);
  int off=0;
  for (int s=0; s<14; ++s) {
    int cp = s ? fp->nb_prefix_samples : fp->nb_prefix_samples0;
    if (s%3!=2) { c16_t tmp[512] __attribute__((aligned(64)))={0}; mod_short_symbol(w->grid[s],tmp,cp,w->sparse+off); }
    off+=512+cp;
  }
  bool exact = off==get_samples_per_slot(0,fp) && off==get_samples_per_slot(1,fp) && !memcmp(w->full,w->sparse,off*sizeof(int32_t));
  free(w);
  if (exact) validated_short_frame=fp;
  LOG_I(PHY,"MSG4_RU_PREFLIGHT samples=%d exact=%d\n",off,exact);
}

static void render_rar_symbols(const feptx_cmd_t *job, rar_symbol_cache_t *symbols)
{
  RU_t *ru = job->ru;
  const NR_DL_FRAME_PARMS *fp = ru->nr_frame_parms;
  const int bins = fp->N_RB_DL * NR_NB_SC_PER_RB;
  int32_t *out = ru->common.txdata[0] + get_samples_slot_timestamp(fp, job->slot);
  c16_t shifted[512] __attribute__((aligned(64))) = {0};
  for (int s = 0; s < job->startSymbol + job->numSymbols; ++s) {
    const int cp = s == 0 ? fp->nb_prefix_samples0 : fp->nb_prefix_samples;
    if (s >= job->startSymbol) {
      if (job->active_symbols & (1 << s)) {
        const c16_t *grid = ru->gNB_list[0]->common_vars.txdataF[0] + s * 512;
        const int count = 512 + cp;
        rar_symbol_cache_t *entry = symbols && bins == 288 && count <= 1024 ? &symbols[s] : NULL;
        if (entry && entry->count == count && memcmp(entry->grid, grid, sizeof(entry->grid)) == 0) {
          memcpy(out, entry->waveform, count * sizeof(*out));
        } else {
          fftshift_inverse(grid, shifted, bins, 512);
          PHY_ofdm_mod((const int *)shifted, out, 512, 1, cp, CYCLIC_PREFIX);
          if (entry) {
            memcpy(entry->grid, grid, sizeof(entry->grid));
            memcpy(entry->waveform, out, count * sizeof(*out));
            entry->count = count;
          }
        }
      } else {
        memset(out, 0, (512 + cp) * sizeof(*out));
      }
    }
    out += 512 + cp;
  }
}

static void render_rar_range(void *arg)
{
  rar_waveform_job_t *job = arg;
  render_rar_symbols(&job->transform, job->symbols);
  completed_task_ans(job->transform.ans);
}

void nr_feptx(void *arg)
{
  feptx_cmd_t *feptx = (feptx_cmd_t *)arg;

  if (feptx->active_symbols >= 0) {
    render_rar_symbols(feptx, NULL);
    completed_task_ans(feptx->ans);
    return;
  }
  RU_t *ru = feptx->ru;
  int slot = feptx->slot;
  int aa = feptx->aid;
  int startSymbol = feptx->startSymbol;
  int numSymbols = feptx->numSymbols;

  if (aa == 0)
    start_meas(&ru->precoding_stats);

  // If there is no digital beamforming we just need to copy the data to RU
  if (ru->config.dbt_config.num_dig_beams == 0 || ru->gNB_list[0]->common_vars.analog_bf) {
    // Inverse FFT shift
    const NR_DL_FRAME_PARMS *fp = &ru->gNB_list[0]->frame_parms;
    for (uint s = startSymbol; s < startSymbol + numSymbols; s++)
      fftshift_inverse(ru->gNB_list[0]->common_vars.txdataF[aa] + s * fp->ofdm_symbol_size,
                       (c16_t *)ru->common.txdataF_BF[aa] + s * fp->ofdm_symbol_size,
                       fp->N_RB_DL * NR_NB_SC_PER_RB,
                       fp->ofdm_symbol_size);
  } else {
    AssertFatal(false, "This needs to be fixed by using appropriate beams from config\n");
  }

  if (aa == 0)
    stop_meas(&ru->precoding_stats);

  ////////////FEPTX////////////
  nr_feptx0(ru, slot, startSymbol, numSymbols, aa);

  // Task completed in //
  completed_task_ans(feptx->ans);
}

// RU FEP TX using thread-pool
void nr_feptx_tp(RU_t *ru, int frame_tx, int slot)
{
  nfapi_nr_config_request_scf_t *cfg = &ru->gNB_list[0]->gNB_config;
  const NR_DL_FRAME_PARMS *fp = ru->nr_frame_parms;

  if (nr_slot_select(cfg, frame_tx, slot) == NR_UPLINK_SLOT)
    return;
  start_meas(&ru->ofdm_total_stats);

  int nt = fp->nb_antennas_tx;
  size_t const sz = nt + (ru->half_slot_parallelization > 0) * nt;
  extern bool nr_b210_rar_for_slot(int, int) __attribute__((weak));
  extern unsigned nr_b210_current_msg4(void) __attribute__((weak));
  const unsigned msg4 = nr_b210_current_msg4 ? nr_b210_current_msg4() : 0;
  const bool msg4_valid = validated_short_frame == &ru->gNB_list[0]->frame_parms;

  static int parity;
  const bool rar = nr_b210_rar_for_slot && nr_b210_rar_for_slot(frame_tx, slot);
  int candidate = -1;
  int active = -1;
  int split = fp->symbols_per_slot >> 1;
  if ((rar || msg4 || (parity == 0 && getenv("OAI_B210_COMPACT_RAR"))) && nt == 1 &&
      ru->num_gNB == 1 && ru->config.dbt_config.num_dig_beams == 0 && fp->Ncp == 0 &&
      fp->numerology_index == 1 && fp->ofdm_symbol_size == 512 && fp->N_RB_DL == 24 && fp->symbols_per_slot == 14) {
    static const c16_t zero[288];
    const c16_t *grid = ru->gNB_list[0]->common_vars.txdataF[0];
    if (msg4 && msg4_valid && short_resources.rnti == msg4 && short_resources.slot == slot) {
      active = short_resources.mask;
      short_resources.rnti = 0;
    } else if (!msg4) {
      active = 0;
      for (int s=0; s<14; ++s)
        if (memcmp(grid+s*512,zero,sizeof(zero))) active |= 1<<s;
      candidate=active;
      if (parity!=1) active=-1;
    }
    int remaining = active < 0 ? 0 : (__builtin_popcount((unsigned)active) + 1) / 2;
    for (int s = 0; remaining > 0 && s < 13; ++s)
      if ((active & (1 << s)) && --remaining == 0)
        split = s + 1;
  }
  // Very short grants can finish on the caller before a worker wakes up.
  // The parity check above guards the same cached transform in both modes.
  if ((rar || msg4) && active > 0 && __builtin_popcount((unsigned)active) <= 4) {
    const char *inline_waveform = getenv("OAI_B210_INLINE_RAR_WAVEFORM");
    if (inline_waveform && strcmp(inline_waveform, "1") == 0) {
      static _Thread_local rar_symbol_cache_t inline_symbols[14];
      static _Thread_local bool announced;
      feptx_cmd_t job = {.ru = ru, .slot = slot, .startSymbol = 0, .numSymbols = 14, .active_symbols = active};
      if (msg4) {
        extern int nr_msg4_copy_control_wave(PHY_VARS_gNB *,unsigned,int,int32_t *);
        int32_t *out=ru->common.txdata[0]+get_samples_slot_timestamp(fp,slot);
        int count=nr_msg4_copy_control_wave(ru->gNB_list[0],msg4,slot,out);
        int used=32-__builtin_clz((unsigned)active);
        int last=used*(512+fp->nb_prefix_samples)+fp->nb_prefix_samples0-fp->nb_prefix_samples;
        int slot_samples=get_samples_per_slot(slot,fp);
        int end=((last+127)/128+1)*128;
        short_burst.rnti=msg4; short_burst.count=slot_samples;
        short_burst.window=end<slot_samples ? end : slot_samples;
        job.startSymbol=count; job.numSymbols=14-count;
        render_rar_symbols(&job,NULL);
      } else render_rar_symbols(&job, inline_symbols);
      stop_meas(&ru->ofdm_mod_stats);
      if (rar && !announced) {
        LOG_I(PHY, "B210 inline RAR waveform: %d active symbols\n", __builtin_popcount((unsigned)active));
        announced = true;
      }
      return;
    }
  }
  // A validated compact RAR has only a few occupied OFDM symbols. Divide
  // those transforms between the RU caller and two dedicated pool workers.
  // Each job owns a contiguous output range, including its silent samples.
  if ((msg4 || (rar && __builtin_popcount((unsigned)active) >= 3)) && active > 0 &&
      ru->threadPool->len_thr == 2 && ru->num_tpcores == 2 &&
      ru->tpcores[0] != ru->ru_thread_core && ru->tpcores[1] != ru->ru_thread_core) {
    static _Thread_local rar_symbol_cache_t symbols[14];
    rar_waveform_job_t jobs[3] = {0};
    task_ans_t completed;
    init_task_ans(&completed, 3);
    int begin = 0;
    int remaining = __builtin_popcount((unsigned)active);
    for (int i = 0; i < 3; ++i) {
      int end = begin;
      int count = (remaining + 2 - i) / (3 - i);
      remaining -= count;
      while (end < 14 && count > 0)
        count -= (active >> end++) & 1;
      if (i == 2)
        end = 14;
      jobs[i].symbols = msg4 ? NULL : symbols;
      jobs[i].transform = (feptx_cmd_t){.ans = &completed, .ru = ru, .slot = slot, .startSymbol = begin,
                               .numSymbols = end - begin, .active_symbols = active};
      if (i < 2)
        pushTpool(ru->threadPool, (task_t){.func = render_rar_range, .args = &jobs[i]});
      else
        render_rar_range(&jobs[i]);
      begin = end;
    }
    join_task_ans(&completed);
    if (msg4) LOG_I(PHY, "MSG4_RU tx=%d.%d rnti=%04x workers=3 mask=%x\n", frame_tx, slot, msg4, active);
    stop_meas(&ru->ofdm_mod_stats);
    return;
  }
  feptx_cmd_t arr[sz];
  task_ans_t ans;
  init_task_ans(&ans, sz);

  int nbfeptx = 0;
  for (int aid = 0; aid < nt; aid++) {
    feptx_cmd_t *feptx_cmd = &arr[nbfeptx];
    feptx_cmd->ans = &ans;
    feptx_cmd->active_symbols = active;
    feptx_cmd->aid = aid;
    feptx_cmd->ru = ru;
    feptx_cmd->slot = slot;
    feptx_cmd->startSymbol = 0;
    feptx_cmd->numSymbols =
        (ru->half_slot_parallelization > 0) ? split : ru->nr_frame_parms->symbols_per_slot;

    task_t t = {.func = nr_feptx, .args = feptx_cmd};
    if (sz == 1)
      t.func(t.args);
    else
      pushTpool(ru->threadPool, t);
    nbfeptx++;
    if (ru->half_slot_parallelization > 0) {
      feptx_cmd_t *feptx_cmd = &arr[nbfeptx];
      feptx_cmd->ans = &ans;
      feptx_cmd->active_symbols = active;
      feptx_cmd->aid = aid;
      feptx_cmd->ru = ru;
      feptx_cmd->slot = slot;
      feptx_cmd->startSymbol = split;
      feptx_cmd->numSymbols = fp->symbols_per_slot - split;

      task_t t = {.func = nr_feptx, .args = feptx_cmd};
      // For one TX antenna the first half is already running in the pool.
      if (nt == 1)
        t.func(t.args);
      else
        pushTpool(ru->threadPool, t);
      nbfeptx++;
    }
  }
  join_task_ans(&ans);

  if (candidate > 0 && !msg4 && parity == 0 && !rar) {
    const int count = get_samples_per_slot(slot, fp);
    int32_t *out = ru->common.txdata[0] + get_samples_slot_timestamp(fp, slot);
    int32_t *reference = malloc_or_fail(count * sizeof(*out));
    memcpy(reference, out, count * sizeof(*out));
    feptx_cmd_t test = {.ru = ru, .slot = slot, .startSymbol = 0, .numSymbols = 14, .active_symbols = candidate};
    render_rar_symbols(&test, NULL);
    const int exact = memcmp(out, reference, count * sizeof(*out)) == 0 ? 1 : -1;
    parity = exact;
    memcpy(out,reference,count*sizeof(*out));
    free(reference);
    LOG_I(PHY, "RAR_OFDM_CHECK match=%d mask=%x samples=%d\n", parity == 1, candidate, count);
  }
  stop_meas(&ru->ofdm_total_stats);
}

// core RX FEP routine, called by threads in RU thread-pool
void nr_fep(void *arg)
{
  feprx_cmd_t *feprx_cmd = (feprx_cmd_t *)arg;
  int slot = feprx_cmd->slot;
  int startSymbol = feprx_cmd->startSymbol;
  int endSymbol = feprx_cmd->endSymbol;

  const NR_DL_FRAME_PARMS *fp = feprx_cmd->fp;
  for (int l = startSymbol; l <= endSymbol; l++) {
    nr_symbol_fep_ul(fp, feprx_cmd->rxdata, &feprx_cmd->rxdataF[l * fp->ofdm_symbol_size], l, slot, feprx_cmd->sample_offet);
    fftshift_inplace(&feprx_cmd->rxdataF[l * fp->ofdm_symbol_size], fp->N_RB_UL * NR_NB_SC_PER_RB, fp->ofdm_symbol_size);
  }

  completed_task_ans(feprx_cmd->ans);
}

// A B210 Msg3 window contains 512 precursor samples, one full slot and 512 trailing samples.
// Publish geometry once, before using the single-RU capture worker. All cached grids are keyed by radio tick.
enum { msg3_fft_size = 512, msg3_symbols = 14, msg3_iq_count = 8704 };
static struct {
  int offsets[msg3_symbols];
  int active_subcarriers;
  RU_t *split_ru;
  const NR_DL_FRAME_PARMS *phase_fp;
  int64_t rotated_tick;
  int rotated_from;
  int64_t short_tick;
  c16_t short_grid[7][msg3_fft_size] __attribute__((aligned(32)));
  c16_t rotated[msg3_symbols][msg3_fft_size] __attribute__((aligned(32)));
  int configured;
  int verified;
  int64_t tick;
  pthread_mutex_t lock;
  c16_t grid[msg3_symbols][msg3_fft_size] __attribute__((aligned(32)));
} msg3_fft = {.lock = PTHREAD_MUTEX_INITIALIZER};

typedef struct {
  const int32_t *iq;
  c16_t (*grid)[msg3_fft_size];
  c16_t (*rotated)[msg3_fft_size];
  int first, end;
  task_ans_t *done;
} msg3_fft_range_t;

static void transform_msg3_range(void *arg)
{
  msg3_fft_range_t *job = arg;
  c16_t samples[msg3_fft_size] __attribute__((aligned(32)));
  const dft_size_idx_t transform = get_dft(msg3_fft_size);
  for (int l = job->first; l < job->end; ++l) {
    memcpy(samples, job->iq + msg3_fft.offsets[l], sizeof(samples));
    c16_t *symbol = job->grid[l];
    dft(transform, (int16_t *)samples, (int16_t *)symbol, 1);
    fftshift_inplace(symbol, msg3_fft.active_subcarriers, msg3_fft_size);
    if (job->rotated) {
      const NR_DL_FRAME_PARMS *fp = msg3_fft.phase_fp;
      memcpy(job->rotated[l],symbol,sizeof(samples));
      apply_nr_rotation_symbol_fftshifted_RX(fp->symbols_per_slot,fp->slots_per_subframe,
          fp->timeshift_symbol_rotation,job->rotated[l],fp->symbol_rotation[1],fp->N_RB_UL,8,l);
    }
  }
  if (job->done) completed_task_ans(job->done);
}

static void transform_msg3_window(const int32_t *iq, c16_t grid[][msg3_fft_size],
                                  c16_t rotated[][msg3_fft_size], int symbols)
{
  RU_t *ru = msg3_fft.split_ru;
  if (!ru || !ru->threadPool || ru->threadPool->len_thr != 2) {
    msg3_fft_range_t job = {iq,grid,rotated,0,symbols,NULL};
    transform_msg3_range(&job);
    return;
  }
  task_ans_t done;
  init_task_ans(&done,2);
  const int split = (symbols + 2) / 3;
  msg3_fft_range_t jobs[] = {{iq,grid,rotated,0,split,&done}, {iq,grid,rotated,split,2*split,&done},
                             {iq,grid,rotated,2*split,symbols,NULL}};
  for (int i=0;i<2;++i)
    pushTpool(ru->threadPool,(task_t){.func=transform_msg3_range,.args=&jobs[i]});
  transform_msg3_range(&jobs[2]);
  join_task_ans(&done);
}

/* Check the exact window origin, CP, circular-frame indexing and FFT shift
 * before enabling the first live cache hit. Use both supported UL slots. */
static bool check_msg3_window(RU_t *ru)
{
  const NR_DL_FRAME_PARMS *fp = ru->nr_frame_parms;
  c16_t *frame = calloc(fp->samples_per_frame, sizeof(*frame));
  if (!frame) return false;
  c16_t reference[msg3_fft_size] __attribute__((aligned(32)));
  c16_t grid[msg3_symbols][msg3_fft_size] __attribute__((aligned(32)));
  c16_t rotated[msg3_symbols][msg3_fft_size] __attribute__((aligned(32)));
  const NR_DL_FRAME_PARMS *phase = msg3_fft.phase_fp;
  uint32_t state = 4751;
  bool exact = true;
  for (int slot = 8; slot <= 18 && exact; slot += 10) {
    int base = (int)get_samples_slot_timestamp(fp, slot) - 512;
    if (base < 0 || base + msg3_iq_count > fp->samples_per_frame) { exact = false; break; }
    for (int i = 0; i < msg3_iq_count; i++) {
      state = state * 1664525u + 1013904223u;
      frame[base+i] = (c16_t){(int16_t)state >> 3, (int16_t)(state >> 16) >> 3};
    }
    transform_msg3_window((const int32_t *)(frame + base), grid, phase ? rotated : NULL, msg3_symbols);
    if (phase && getenv("OAI_B210_SHORT_MSG3")) {
      c16_t short_raw[7][msg3_fft_size] __attribute__((aligned(32)));
      c16_t short_rot[7][msg3_fft_size] __attribute__((aligned(32)));
      transform_msg3_window((const int32_t *)(frame + base),short_raw,short_rot,7);
      exact = !memcmp(short_raw,grid,sizeof(short_raw)) && !memcmp(short_rot,rotated,sizeof(short_rot));
    }
    for (int l = 0; l < msg3_symbols && exact; l++) {
      nr_symbol_fep_ul(fp, frame, reference, l, slot, ru->N_TA_offset);
      fftshift_inplace(reference, msg3_fft.active_subcarriers, msg3_fft_size);
      exact = !memcmp(grid[l], reference, sizeof(reference));
      if (exact && phase) {
        apply_nr_rotation_symbol_fftshifted_RX(phase->symbols_per_slot,phase->slots_per_subframe,
            phase->timeshift_symbol_rotation,reference,phase->symbol_rotation[1],phase->N_RB_UL,slot,l);
        exact = !memcmp(rotated[l],reference,sizeof(reference));
      }
    }
  }
  free(frame);
  return exact;
}

void nr_b210_configure_msg3_fft(RU_t *ru)
{
  const NR_DL_FRAME_PARMS *fp = ru->nr_frame_parms;
  if (fp->nb_antennas_rx != 1 || fp->numerology_index != 1 || fp->ofdm_symbol_size != msg3_fft_size
      || fp->symbols_per_slot != msg3_symbols || fp->N_RB_UL != 24 || !fp->ofdm_offset_divisor) return;
  for (int l = 0; l < msg3_symbols; ++l) {
    int start = 0;
    for (int slot = 8; slot <= 18; slot += 10) {
      int offset = 512 + (int)get_samples_symbol_timestamp(fp, slot, l)
                   + (int)get_samples_symbol_duration(fp, slot, l, 1) - msg3_fft_size
                   - (int)(fp->nb_prefix_samples / fp->ofdm_offset_divisor) - (int)ru->N_TA_offset;
      if (offset < 0 || offset + msg3_fft_size > msg3_iq_count || (slot == 18 && start != offset)) return;
      start = offset;
    }
    msg3_fft.offsets[l] = start;
  }
  if (getenv("OAI_B210_MSG4_AIR") && ru->num_gNB == 1 && ru->gNB_list[0]->phase_comp)
    msg3_fft.phase_fp = &ru->gNB_list[0]->frame_parms;
  msg3_fft.split_ru = ru;
  msg3_fft.active_subcarriers = fp->N_RB_UL * NR_NB_SC_PER_RB;
  if (getenv("OAI_B210_MSG3_HANDOFF")) {
    msg3_fft.verified = check_msg3_window(ru) ? 1 : 0;
    LOG_I(PHY, "MSG3_FFT_STARTUP exact=%d slots=8,18 symbols=14\n", msg3_fft.verified);
  }
  __atomic_store_n(&msg3_fft.configured, 1, __ATOMIC_RELEASE);
}

static int64_t msg3_fft_us(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

// Called by the sole USB packet drain for a committed seven-symbol PUSCH.
// A truncated burst can only publish if every FFT input sample is present.
bool nr_b210_prepare_short_fft(int64_t tick, const int32_t *iq, int available)
{
  if (!__atomic_load_n(&msg3_fft.configured,__ATOMIC_ACQUIRE) || !msg3_fft.phase_fp ||
      msg3_fft.phase_fp->slots_per_subframe != 2 || available < msg3_fft.offsets[6] + msg3_fft_size) return false;
  c16_t raw[7][msg3_fft_size] __attribute__((aligned(32)));
  c16_t rotated[7][msg3_fft_size] __attribute__((aligned(32)));
  const int64_t begin = msg3_fft_us();
  transform_msg3_window(iq,raw,rotated,7);
  pthread_mutex_lock(&msg3_fft.lock);
  const bool valid = msg3_fft.verified == 1;
  if (valid) {
    memcpy(msg3_fft.short_grid,rotated,sizeof(rotated));
    msg3_fft.short_tick = tick;
  }
  pthread_mutex_unlock(&msg3_fft.lock);
  if (valid) LOG_I(PHY,"MSG3_SHORT_FFT tick=%ld samples=%d begin_us=%ld ready_us=%ld\n",(long)tick,available,(long)begin,(long)msg3_fft_us());
  return valid;
}

bool nr_b210_copy_short_fft(int64_t tick, int slot, c16_t *out)
{
  if (!tick || (slot != 8 && slot != 18) || pthread_mutex_trylock(&msg3_fft.lock)) return false;
  const bool ready = tick == msg3_fft.short_tick && msg3_fft.verified == 1;
  if (ready) memcpy(out,msg3_fft.short_grid,sizeof(msg3_fft.short_grid));
  pthread_mutex_unlock(&msg3_fft.lock);
  return ready;
}

void nr_b210_precompute_msg3_fft(int64_t tick, const int32_t *iq)
{
  if (!__atomic_load_n(&msg3_fft.configured, __ATOMIC_ACQUIRE)) return;
  const int64_t begin = msg3_fft_us();
  c16_t grid[msg3_symbols][msg3_fft_size] __attribute__((aligned(32)));
  c16_t rotated[msg3_symbols][msg3_fft_size] __attribute__((aligned(32)));
  const bool rotate = msg3_fft.phase_fp && msg3_fft.phase_fp->slots_per_subframe == 2;
  transform_msg3_window(iq,grid,rotate ? rotated : NULL,msg3_symbols);
  pthread_mutex_lock(&msg3_fft.lock);
  memcpy(msg3_fft.grid,grid,sizeof(grid));
  if (rotate) memcpy(msg3_fft.rotated,rotated,sizeof(rotated));
  msg3_fft.tick = tick;
  msg3_fft.rotated_from = rotate ? 0 : msg3_symbols;
  msg3_fft.rotated_tick = rotate ? tick : 0;
  pthread_mutex_unlock(&msg3_fft.lock);
  LOG_I(PHY,"MSG3_FFT ready tick=%ld begin_us=%ld end_us=%ld rotated=%d\n",(long)tick,(long)begin,(long)msg3_fft_us(),rotate);
}

/* The FFT worker rotates high symbols first while the inline RU handles low
 * symbols. Use only the completed tail of the same hardware capture. */
bool nr_b210_copy_rotated_tail(int64_t tick, int slot, int first, c16_t *dest)
{
  if ((slot != 8 && slot != 18) || pthread_mutex_trylock(&msg3_fft.lock) != 0) return false;
  const bool done = msg3_fft.verified == 1 && msg3_fft.tick == tick && first >= msg3_fft.rotated_from;
  if (done) memcpy(dest, msg3_fft.rotated[first], (msg3_symbols-first)*sizeof(msg3_fft.rotated[0]));
  pthread_mutex_unlock(&msg3_fft.lock);
  return done;
}

/* Snapshot only a validated, complete FFT. Publication and replacement use
 * the same lock. A miss leaves both the radio buffer and PUSCH queue intact. */
bool nr_b210_copy_grant_fft(int64_t tick, int slot, c16_t *out, bool *rotated)
{
  if (tick <= 0 || pthread_mutex_trylock(&msg3_fft.lock) != 0) return false;
  const bool ready = msg3_fft.verified == 1 && msg3_fft.tick == tick;
  *rotated = ready && (slot == 8 || slot == 18) && msg3_fft.rotated_tick == tick;
  if (ready) memcpy(out, *rotated ? msg3_fft.rotated : msg3_fft.grid, sizeof(msg3_fft.grid));
  pthread_mutex_unlock(&msg3_fft.lock);
  return ready;
}

static bool consume_msg3_fft(int64_t tick, c16_t *out, bool compare)
{
  if (tick <= 0 || pthread_mutex_trylock(&msg3_fft.lock) != 0) return false;
  bool hit = false;
  if (msg3_fft.tick == tick) {
    if (compare && msg3_fft.verified == 0) {
      msg3_fft.verified = memcmp(out, msg3_fft.grid, sizeof(msg3_fft.grid)) == 0 ? 1 : -1;
      LOG_I(PHY, "MSG3_FFT parity tick=%ld exact=%d\n", (long)tick, msg3_fft.verified == 1);
    } else if (!compare && msg3_fft.verified == 1) {
      memcpy(out, msg3_fft.grid, sizeof(msg3_fft.grid));
      hit = true;
    }
    if (hit || compare) msg3_fft.tick = 0;
  }
  pthread_mutex_unlock(&msg3_fft.lock);
  return hit;
}

extern int64_t nr_b210_confirmed_msg3_tick(void) __attribute__((weak));
// RU RX FEP using thread-pool
extern bool nr_b210_current_msg3(int,int) __attribute__((weak));
void nr_fep_tp(RU_t *ru, int slot)
{
  int nbfeprx = 0;
  start_meas(&ru->ofdm_demod_stats);

  NR_DL_FRAME_PARMS *fp = ru->nr_frame_parms;
  int nt = fp->nb_antennas_rx;
  int tasks_per_slot = (ru->half_slot_parallelization > 0) ? 2 : 1;
  if (nt == 1 && nr_b210_current_msg3 && nr_b210_current_msg3(ru->proc.frame_rx,slot)) tasks_per_slot = 1;
  size_t const sz = nt * tasks_per_slot;
  feprx_cmd_t arr[sz];
  task_ans_t ans;
  int rxdataF_offset = (slot % RU_RX_SLOT_DEPTH) * fp->symbols_per_slot * fp->ofdm_symbol_size;

  const bool target = __atomic_load_n(&msg3_fft.configured, __ATOMIC_ACQUIRE) && nt == 1
                      && nr_b210_current_msg3 && nr_b210_current_msg3(ru->proc.frame_rx, slot)
                      && nr_b210_confirmed_msg3_tick;
  const int64_t tick = target ? nr_b210_confirmed_msg3_tick() : 0;
  c16_t *grid = target ? (c16_t *)&ru->common.rxdataF[0][rxdataF_offset] : NULL;
  if (target && consume_msg3_fft(tick, grid, false)) {
    LOG_I(PHY, "MSG3_FFT reused tick=%ld rx=%d.%d\n", (long)tick, ru->proc.frame_rx, slot);
    stop_meas(&ru->ofdm_demod_stats);
    return;
  }
  init_task_ans(&ans, sz);
  int symbols_per_task = fp->symbols_per_slot / tasks_per_slot;

  for (int task_idx = 0; task_idx < tasks_per_slot; task_idx++) {
    int start_symbol = task_idx * symbols_per_task;
    int end_symbol = (task_idx + 1) * symbols_per_task - 1;
    if (task_idx == tasks_per_slot - 1)
      end_symbol = fp->symbols_per_slot - 1;

    for (int aid = 0; aid < nt; aid++) {
      feprx_cmd_t *feprx_cmd = &arr[nbfeprx];
      feprx_cmd->ans = &ans;
      feprx_cmd->fp = fp;
      feprx_cmd->slot = ru->proc.tti_rx;
      feprx_cmd->startSymbol = start_symbol;
      feprx_cmd->endSymbol = end_symbol;
      feprx_cmd->rxdata = (const c16_t *)ru->common.rxdata[aid];
      feprx_cmd->rxdataF = (c16_t *)&ru->common.rxdataF[aid][rxdataF_offset];
      feprx_cmd->sample_offet = ru->N_TA_offset;

      task_t t = {.func = nr_fep, .args = feprx_cmd};
      if (sz == 1)
        t.func(t.args);
      else
        pushTpool(ru->threadPool, t);
      nbfeprx++;
    }
  }
  join_task_ans(&ans);
  if (target) consume_msg3_fft(tick, grid, true);
  stop_meas(&ru->ofdm_demod_stats);
}
