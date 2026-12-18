/*
 * SPDX-License-Identifier: LicenseRef-CSSL-1.0
 */

/*!
 * \brief Top-level routines for generating and decoding the PRACH physical channel V15.4 2018-12
 */

#include "common/utils/nr/b210_prach_profile.h"
#include "PHY/defs_gNB.h"
#include <pthread.h>
#include "SCHED_NR/sched_nr.h"
#include "PHY/NR_TRANSPORT/nr_transport_proto.h"
#include "PHY/NR_TRANSPORT/nr_transport_common_proto.h"
#include "openair1/PHY/NR_TRANSPORT/nr_prach.h"

typedef struct {
  int reps;
  int Ncp;
  int dftlen;
  int N_ZC;
  int k;
  dft_size_idx_t dftsize;
  int sample_offset_slot;
} prach_ru_params_t;

static prach_ru_params_t get_prach_ru_params(prach_item_t *p,
                                             int prachStartSymbol,
                                             NR_DL_FRAME_PARMS *fp)
{
  prach_ru_params_t par = {0};
  const int sum = fp->ofdm_symbol_size + fp->nb_prefix_samples;
  const int sum0 = fp->ofdm_symbol_size + fp->nb_prefix_samples0;
  if (prachStartSymbol == 0) {
    par.sample_offset_slot = 0;
  } else if (fp->slots_per_subframe == 1) {
    if (prachStartSymbol <= 7)
      par.sample_offset_slot = sum * (prachStartSymbol - 1) + sum0;
    else
      par.sample_offset_slot = sum * (prachStartSymbol - 2) + sum0 * 2;
  } else {
    if (!(p->slot % (fp->slots_per_subframe / 2)))
      par.sample_offset_slot = sum * (prachStartSymbol - 1) + sum0;
    else
      par.sample_offset_slot = sum * prachStartSymbol;
  }

  int mu = p->numerology_index;

  if (p->prach_sequence_length == 0) {
    switch (p->pdu.prach_format) {
      case 0:
        par.reps = 1;
        par.Ncp = 3168;
        par.dftlen = 24576;
        break;

      case 1:
        par.reps = 2;
        par.Ncp = 21024;
        par.dftlen = 24576;
        break;

      case 2:
        par.reps = 4;
        par.Ncp = 4688;
        par.dftlen = 24576;
        break;

      case 3:
        par.reps = 4;
        par.Ncp = 3168;
        par.dftlen = 6144;
        break;

      default:
        AssertFatal(1 == 0, "Illegal prach format %d for length 839\n", p->pdu.prach_format);
        break;
    }
  } else {
    switch (p->pdu.prach_format) {
      case 4: // A1
        par.reps = 2;
        par.Ncp = 288 >> mu;
        break;

      case 5: // A2
        par.reps = 4;
        par.Ncp = 576 >> mu;
        break;

      case 6: // A3
        par.reps = 6;
        par.Ncp = 864 >> mu;
        break;

      case 7: // B1
        par.reps = 2;
        par.Ncp = 216 >> mu;
        break;

      case 8: // B4
        par.reps = 12;
        par.Ncp = 936 >> mu;
        break;

      case 9: // C0
        par.reps = 1;
        par.Ncp = 1240 >> mu;
        break;

      case 10: // C2
        par.reps = 4;
        par.Ncp = 2048 >> mu;
        break;

      default:
        AssertFatal(1 == 0, "unknown prach format %x\n", p->pdu.prach_format);
        break;
    }
    par.dftlen = 2048 >> mu;
  }

  if (p->numerology_index == 0) {
    if (prachStartSymbol == 0 || prachStartSymbol == 7)
      par.Ncp += 16;
  } else {
    if (p->slot % (fp->slots_per_subframe / 2) == 0 && prachStartSymbol == 0)
      par.Ncp += 16;
  }

  switch(fp->samples_per_subframe) {
  case 7680:
    // 5 MHz @ 7.68 Ms/s
    par.Ncp >>= 2;
    par.dftlen >>= 2;
    break;

  case 15360:
    // 10, 15 MHz @ 15.36 Ms/s
    par.Ncp >>= 1;
    par.dftlen >>= 1;
    break;

  case 23040:
    // 20 MHz @ 23.04 Ms/s
    par.Ncp = (par.Ncp * 3) / 4;
    par.dftlen = (par.dftlen * 3) / 4;
    break;

  case 30720:
    // 20, 25, 30 MHz @ 30.72 Ms/s
    break;

  case 46080:
    // 40 MHz @ 46.08 Ms/s
    par.Ncp = (par.Ncp*3)/2;
    par.dftlen = (par.dftlen*3)/2;
    break;

  case 61440:
    // 40, 50, 60 MHz @ 61.44 Ms/s
    par.Ncp <<= 1;
    par.dftlen <<= 1;
    break;

  case 92160:
    // 50, 60, 70, 80, 90 MHz @ 92.16 Ms/s
    par.Ncp *= 3;
    par.dftlen *= 3;
    break;

  case 122880:
    // 70, 80, 90, 100 MHz @ 122.88 Ms/s
    par.Ncp <<= 2;
    par.dftlen <<= 2;
    break;

  case 184320:
    // 100 MHz @ 184.32 Ms/s
    par.Ncp = par.Ncp*6;
    par.dftlen = par.dftlen*6;
    break;

  case 245760:
    // 200 MHz @ 245.76 Ms/s
    par.Ncp <<= 3;
    par.dftlen <<= 3;
    break;

  default:
    AssertFatal(1==0,"sample rate %f MHz not supported for numerology %d\n", fp->samples_per_subframe / 1000.0, mu);
  }

  par.dftsize = get_dft(par.dftlen);
  par.N_ZC = (p->prach_sequence_length == 0) ? 839 : 139;

  const unsigned int K = get_prach_K(p->prach_sequence_length, p->pdu.prach_format, p->numerology_index, p->mu);
  const uint8_t kbar = get_PRACH_k_bar(p->mu, p->numerology_index);

  int n_ra_prb = p->msg1_frequencystart;
  int k                   = (12*n_ra_prb) - 6*fp->N_RB_UL;

  if (k<0) k+=(fp->ofdm_symbol_size);
  
  k*=K;
  k+=kbar;
  par.k = k;

  return par;
}

bool nr_prach_in_slice(prach_item_t *p, NR_DL_FRAME_PARMS *fp, int ta, int begin, int end)
{
  if (p->pdu.num_prach_ocas != 1) return false;
  prach_ru_params_t par = get_prach_ru_params(p, p->pdu.prach_start_symbol, fp);
  int first = par.sample_offset_slot - ta + par.Ncp;
  int last = first + par.reps * par.dftlen;
  static unsigned traces;
  if (traces++ % 128 == 0)
    LOG_I(PHY,"PRACH_SLICE real=[%d,%d) fft=[%d,%d) symbol=%d\n",begin,end,first,last,p->pdu.prach_start_symbol);
  return first >= begin && last <= end;
}

void init_nr_prach(PHY_VARS_gNB *gNB)
{
  int num_prach = 16;
  bool ret;
  ret = spsc_q_alloc(&gNB->prach_ru_queue, num_prach, sizeof(prach_item_t));
  DevAssert(ret);
  ret = spsc_q_alloc(&gNB->prach_l1rx_queue, num_prach, sizeof(prach_item_t));
  DevAssert(ret);
}

void reset_nr_prach(PHY_VARS_gNB *gNB)
{
  spsc_q_free(&gNB->prach_ru_queue);
  spsc_q_free(&gNB->prach_l1rx_queue);
}

void free_nr_prach_entry(prach_item_t *p)
{
  free(p->prach_buf);
}

static bool drop_old_prach(const void *data, void *user)
{
  const prach_item_t *p = data;
  const fsn_t *now = user;
  // account for long PRACH over more than 1 slot
  const fsn_t t = {p->frame, p->slot + p->num_slots - 1, now->mu};
  bool drop = fsn_in_the_past(t, *now);
  if (drop)
    LOG_E(NR_PHY, "%4d.%2d PRACH job is in the past (%4d.%2d)\n", now->f, now->s, t.f, t.s);
  return drop;
}

static bool get_current_prach(const void *data, void *user)
{
  const prach_item_t *p = data;
  const fsn_t *now = user;
  // account for long PRACH over more than 1 slot
  const fsn_t t = {p->frame, p->slot + p->num_slots - 1, now->mu};
  return fsn_equal(t, *now);
}

bool get_next_nr_prach(spsc_q_t *q, const fsn_t *now, prach_item_t *p)
{
  spsc_q_drop_while(q, drop_old_prach, (void *)now);
  return spsc_q_get_if(q, get_current_prach, (void *)now, p, sizeof(*p));
}

void nr_schedule_rx_prach(PHY_VARS_gNB *gNB, int SFN, int Slot, nfapi_nr_prach_pdu_t *prach_pdu)
{
  const int fmt = prach_pdu->prach_format;
  const NR_DL_FRAME_PARMS *fp = &gNB->frame_parms;
  const nfapi_nr_prach_config_t *cfg = &gNB->gNB_config.prach_config;
  const nfapi_nr_num_prach_fd_occasions_t *occ = &cfg->num_prach_fd_occasions_list[prach_pdu->num_ra];
  const int num_rx_per_beam = gNB->frame_parms.nb_antennas_rx / gNB->common_vars.num_beams_period;
  prach_item_t prach = {
      .frame = SFN,
      .slot = Slot,
      .num_slots = fmt < 4 ? get_long_prach_dur(fmt, fp->numerology_index) : 1,
      .pdu = *prach_pdu,
      .rootSequenceIndex = occ->prach_root_sequence_index.value,
      .numrootSequenceIndex = occ->num_root_sequences.value,
      .msg1_frequencystart = occ->k1.value,
      .mu = cfg->prach_sub_c_spacing.value,
      .prach_sequence_length = cfg->prach_sequence_length.value,
      .restricted_set = cfg->restricted_set_config.value,
      .numerology_index = fp->numerology_index,
      .nb_rx = num_rx_per_beam,
      .Xu = gNB->X_u,
      .rx_prach = &gNB->rx_prach,
      // TODO can be made permanently allocated?
      .prach_buf = calloc_or_fail(1, sizeof(c16_t) * prach.nb_rx * NUMBER_OF_NR_RU_PRACH_OCCASIONS_MAX * NR_PRACH_SEQ_LEN_L),
  };
  const int num_beams = prach_pdu->beamforming.dig_bf_interface;
  int n_symb = get_nr_prach_duration(prach_pdu->prach_format);
  AssertFatal(num_beams < NFAPI_MAX_NUM_BG_IF, "impossible beams size %d\n", num_beams);
  for (int i = 0; i < num_beams; i++) {
    int fapi_beam_idx = prach_pdu->beamforming.prgs_list[0].dig_bf_interface_list[i].beam_idx;
    int start_symb = prach_pdu->prach_start_symbol + i * n_symb;
    int bitmap = SL_to_bitmap(start_symb, n_symb);
    if (gNB->common_vars.beam_id) {
      // TODO: Remove assumption of contiguous ports after DAS is properly handled in beamforming
      uint16_t ant_start = get_first_ant_idx(gNB->enable_analog_das,
                                             num_rx_per_beam,
                                             fapi_beam_idx,
                                             prach_pdu->param_v4.spatialStreamIndices[i * num_rx_per_beam]);
      beam_index_allocation(fapi_beam_idx,
                            ant_start,
                            num_rx_per_beam,
                            NR_SYMBOLS_PER_SLOT,
                            Slot,
                            bitmap,
                            gNB->frame_parms.nb_antennas_rx,
                            gNB->common_vars.beam_id);
      prach.ant_start = ant_start;
    }
  }
  bool found = spsc_q_put(&gNB->prach_ru_queue, &prach, sizeof(prach));
  if (!found)
    LOG_W(NR_PHY, "%4d.%2d PRACH occ queue is full: dropping PRACH request\n", SFN, Slot);
}

static void combine_rep(const prach_ru_params_t *params, c16_t *prach2, c16_t *out)
{
  // do DFT for the specific repetition
  c16_t tmp[params->dftlen] __attribute__((aligned(32)));
  dft(params->dftsize, (int16_t *)prach2, (int16_t *)tmp, 1);
  // Coherent combining of PRACH repetitions (assumes channel does not change, to be revisted for "long" PRACH)
  int k2 = params->k;
  for (int j = 0; j < params->N_ZC; j++, k2++) {
    if (k2 == params->dftlen)
      k2 = 0;
    out[j] = c16add(out[j], tmp[k2]);
  }
}

static void rx_nr_prach_ru_internal_rep(prach_item_t *p,
                                        int ant_offset,
                                        int32_t **rxdata,
                                        NR_DL_FRAME_PARMS *fp,
                                        int N_TA_offset,
                                        int rep,
                                        const prach_ru_params_t *params,
                                        c16_t (*rxsigF)[NR_PRACH_SEQ_LEN_L])
{
  AssertFatal(rep >= 0 && rep < params->reps, "rep %d is out of range (reps = %d)\n", rep, params->reps);

  int slot2 = p->prach_sequence_length ? p->slot : p->slot;
  int sample_offset = get_samples_slot_timestamp(fp, slot2) + params->sample_offset_slot - N_TA_offset + params->Ncp + rep * params->dftlen;

  for (int aa = 0; aa < p->nb_rx; aa++) {
    int idx = ant_offset + aa;
    c16_t *prach2 = (c16_t *)&rxdata[idx][sample_offset];

    combine_rep(params, prach2, rxsigF[aa]);
  }
}

static void rx_nr_prach_ru_internal(prach_item_t *p,
                                    int prachStartSymbol,
                                    int prachOccasion,
                                    int32_t **rxdata,
                                    NR_DL_FRAME_PARMS *fp,
                                    int N_TA_offset,
                                    bool das)
{
  prach_ru_params_t params = get_prach_ru_params(p, prachStartSymbol, fp);
  c16_t rxsigF_tmp[p->nb_rx][NR_PRACH_SEQ_LEN_L];
  memset(rxsigF_tmp, 0, sizeof(rxsigF_tmp));

  const uint8_t num_beams = p->pdu.beamforming.dig_bf_interface;
  // When more than one beams, then each occasion is on one beam
  int ant_offset = 0;
  if (num_beams > 1) {
    AssertFatal(prachOccasion < num_beams, "Num of PRACH Occasions must be same as number of beams in beamforming mode\n");
    ant_offset = prachOccasion * p->nb_rx;
  }

  // TODO: Remove assumption of contiguous ports after DAS is properly handled in beamforming
  uint16_t ant_start =
      get_first_ant_idx(das,
                        p->nb_rx,
                        p->pdu.beamforming.prgs_list[0].dig_bf_interface_list[0].beam_idx,
                        p->pdu.param_v4.numSpatialStreamIndices > 0 ? p->pdu.param_v4.spatialStreamIndices[ant_offset] : 0);

  for (int rep = 0; rep < params.reps; rep++) {
    rx_nr_prach_ru_internal_rep(p, ant_start, rxdata, fp, N_TA_offset, rep, &params, rxsigF_tmp);
  }

  for (int aa = 0; aa < p->nb_rx; aa++) {
    memcpy(p->prach_buf[aa][prachOccasion], rxsigF_tmp[aa], sizeof(c16_t) * params.N_ZC);
  }
}

/* All reads for an occasion use the same captured time-domain buffer. Each
 * worker writes only its own frequency-domain samples and detector result. */
typedef struct {
  prach_item_t *p;
  RU_t *ru;
  const prach_item_t *input;
  int occasion, start_symbol;
  task_ans_t *done;
} prach_worker_t;

static int64_t prach_monotonic_us(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static void transform_and_detect(void *arg)
{
  prach_worker_t *job = arg;
  prach_item_t *p = job->p;
  RU_t *ru = job->ru;
  const int oc = job->occasion;
  rx_nr_prach_ru_internal(p, job->start_symbol, oc, ru->common.rxdata,
                          ru->nr_frame_parms, ru->N_TA_offset, ru->gNB_list[0]->enable_analog_das);
  /* rx_nr_prach instruments its input. Keep worker counters separate. */
  time_stats_t local_stats = {0};
  prach_item_t local = *job->input;
  local.rx_prach = &local_stats;
  const int64_t begin = prach_monotonic_us();
  const rx_prach_out_t result = rx_nr_prach(&local, oc);
  const int64_t end = prach_monotonic_us();
  p->occasions[oc].enter_us = begin;
  p->occasions[oc].detect_us = end;
  p->occasions[oc].result = result;
  completed_task_ans(job->done);
}

/* The radio workers own their FFT accumulators. Only immutable geometry and
 * completed, timestamped results cross the radio/RU thread boundary. */
static pthread_mutex_t fragment_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
  prach_item_t model;
  prach_ru_params_t params[3];
  c16_t root[839];
  unsigned generation;
  int ta, verify, disabled;
  bool active;
  struct {
    int64_t tick;
    unsigned generation;
    c16_t fd[139];
    rx_prach_out_t result;
    int64_t enter_us, detect_us;
  } done[3];
} stream;

// One radio thread and the RU may finish a four-repetition RO0 in either order.
// Under fragment_lock, accept only the same geometry, tick, bins and decision.
static void verify_ro0(unsigned generation, int64_t tick, bool ru, const c16_t *fd, rx_prach_out_t result)
{
  static struct {
    unsigned generation;
    int64_t tick;
    bool ru;
    c16_t fd[139];
    rx_prach_out_t result;
  } pending[8];
  if (tick <= 0 || !stream.active || stream.disabled || stream.verify || generation != stream.generation)
    return;
  unsigned slot = (tick / 76800 / 4) % 8;
  if (pending[slot].generation == generation && pending[slot].tick == tick && pending[slot].ru != ru) {
    if (!memcmp(fd, pending[slot].fd, sizeof(pending[slot].fd)) && !memcmp(&result, &pending[slot].result, sizeof(result))) {
      stream.verify = 1;
      LOG_I(PHY, "PRACH_STREAM verified RO0 tick=%ld ru_last=%d\n", tick, ru);
    }
    return;
  }
  pending[slot].generation = generation;
  pending[slot].tick = tick;
  pending[slot].ru = ru;
  memcpy(pending[slot].fd, fd, sizeof(pending[slot].fd));
  pending[slot].result = result;
}

#ifdef __riscv_vector
#include <riscv_vector.h>
#endif

// Keep the existing signed mean, including truncation towards zero for odd sums.
static inline void a2_pair_mean(const c16_t *a, const c16_t *b, c16_t *restrict pair)
{
#ifdef __riscv_vector
  for (int j = 0; j < 1024;) {
    size_t n = __riscv_vsetvl_e16m2(1024 - j);
    vint16m2_t x = __riscv_vle16_v_i16m2((const int16_t *)a + j, n);
    vint16m2_t y = __riscv_vle16_v_i16m2((const int16_t *)b + j, n);
    vint32m4_t s = __riscv_vwadd_vv_i32m4(x, y, n);
    s = __riscv_vsub_vv_i32m4(s, __riscv_vsra_vx_i32m4(s, 31, n), n);
    __riscv_vse16_v_i16m2((int16_t *)pair + j, __riscv_vnsra_wx_i16m2(s, 1, n), n);
    j += n;
  }
#else
  for (int j = 0; j < 512; ++j) {
    pair[j].r = ((int)a[j].r + b[j].r) / 2;
    pair[j].i = ((int)a[j].i + b[j].i) / 2;
  }
#endif
}

// One antenna, one root, short A2, contiguous allocation, eight preambles.
// Feed the allocated bins directly into the correlation, then score only
// the same delay bins as rx_nr_prach, retaining the dB tie break.
static rx_prach_out_t a2_pair_detect(c16_t *pair, const c16_t *root, int k, int ncs)
{
  c16_t spectrum[512] __attribute__((aligned(64)));
  c16_t bins[256] __attribute__((aligned(64)));
  c16_t delay[256] __attribute__((aligned(64)));
  dft(DFT_512, (int16_t *)pair, (int16_t *)spectrum, 1);
  for (int j = 0; j < 139; ++j)
    bins[j] = c16MulConjShift(root[j], spectrum[k + j], 15);
  memset(bins + 139, 0, (256 - 139) * sizeof(c16_t));
  idft(IDFT_256, (int16_t *)bins, (int16_t *)delay, 1);
  rx_prach_out_t out = {0};
  const int width = (ncs << 8) / 139;
  for (int p = 0; p < 8; ++p) {
    const int start = p ? ((139 - p * ncs) << 8) / 139 : 0;
    for (int i = 0; i < width; i++) {
      c16_t v = delay[start + i];
      const int e = dB_fixed_times10(squaredMod(v) >> 8);
      if (e > out.max_preamble_energy || (e == out.max_preamble_energy && i < out.max_preamble_delay_raw)) {
        out.max_preamble = p;
        out.max_preamble_energy = e;
        out.max_preamble_delay_raw = i;
      }
    }
  }
  out.max_preamble_delay = (out.max_preamble_delay_raw + 1U) / 2U;
  return out;
}

static void process_b210_prach_fragment(int64_t tick, const int32_t *iq, int count, int oc, bool preview)
{
  extern bool nr_b210_plan_wants(int64_t) __attribute__((weak));
  extern void nr_b210_plan_detect(int64_t,int,int,int) __attribute__((weak));
  static _Thread_local struct {
    int64_t tick;
    unsigned generation;
    int reps, start;
    bool early, folded_checked;
    rx_prach_out_t first;
    c16_t solo[1][NUMBER_OF_NR_RU_PRACH_OCCASIONS_MAX][NR_PRACH_SEQ_LEN_L];
    prach_ru_params_t q;
    prach_item_t model;
    c16_t root[1][839];
    c16_t fd[1][NUMBER_OF_NR_RU_PRACH_OCCASIONS_MAX][NR_PRACH_SEQ_LEN_L];
  } w;
  if (oc < 0 || oc >= 3) return;
  if (!w.generation || tick != w.tick) {
    pthread_mutex_lock(&fragment_lock);
    if (!stream.active || stream.disabled) {
      pthread_mutex_unlock(&fragment_lock);
      return;
    }
    w.folded_checked = false;
    w.early = oc == 0 && stream.verify && nr_b210_plan_wants && nr_b210_plan_wants(tick);
    w.generation = stream.generation;
    w.model = stream.model;
    memcpy(w.root[0], stream.root, 139 * sizeof(c16_t));
    w.q = stream.params[oc];
    w.start = 512 + w.q.sample_offset_slot - stream.ta + w.q.Ncp;
    pthread_mutex_unlock(&fragment_lock);
    w.model.Xu = w.root;
    w.model.prach_buf = w.fd;
    w.tick = tick;
    w.reps = 0;
    memset(w.fd[0][oc], 0, sizeof(w.fd[0][oc]));
  }
  if (w.reps == w.q.reps || w.start < 0) return;
  // Look for the same signal in two physically distinct A2 repetitions.
  // Use a single FFT/search for the coherent mean only on strong coherent IQ.
  // The standard four-repetition reference below always remains independent.
  if (preview && w.early && !w.folded_checked && w.q.N_ZC == 139 && w.q.dftlen == 512
      && w.q.reps >= 2 && count >= w.start + 2 * w.q.dftlen && nr_b210_plan_detect) {
    w.folded_checked = true;
    const int64_t begin = prach_monotonic_us();
    const c16_t *a = (const c16_t *)iq + w.start;
    const c16_t *b = a + 512;
    int64_t pa = 0, pb = 0, cross = 0;
    for (int j = 0; j < 512; j += 4) {
      pa += (int64_t)a[j].r*a[j].r + (int64_t)a[j].i*a[j].i;
      pb += (int64_t)b[j].r*b[j].r + (int64_t)b[j].i*b[j].i;
      cross += (int64_t)a[j].r*b[j].r + (int64_t)a[j].i*b[j].i;
    }
    if (pa && pb && pa < 2*pb && pb < 2*pa && cross > 0
        && (double)cross * cross > 0.36 * (double)pa * pb) {
      c16_t folded[512] __attribute__((aligned(32)));
      a2_pair_mean(a, b, folded);
      rx_prach_out_t hit;
      const int ncs = w.model.pdu.num_cs;
      if (w.q.k >= 0 && w.q.k + 139 <= 512 && ncs > 0 && 8 * ncs <= 139 && b210_ra_preamble_count() == 8) {
        hit = a2_pair_detect(folded, w.root[0], w.q.k, ncs);
      } else {
        memset(w.solo[0][0], 0, 139 * sizeof(c16_t));
        combine_rep(&w.q, folded, w.solo[0][0]);
        time_stats_t stats = {0};
        w.model.rx_prach = &stats;
        w.model.prach_buf = w.solo;
        hit = rx_nr_prach(&w.model, 0);
        w.model.prach_buf = w.fd;
      }
      const int64_t complete = prach_monotonic_us();
      nr_b210_plan_detect(tick,hit.max_preamble,hit.max_preamble_delay,hit.max_preamble_energy - 60);
      if (hit.max_preamble_energy > 250)
        LOG_I(PHY,"PRACH_FOLDED tick=%ld rapid=%d ta=%d energy=%d begin_us=%ld result_us=%ld\n",tick,hit.max_preamble,hit.max_preamble_delay,hit.max_preamble_energy,begin,complete);
    }
  }
  // The USB drain only evaluates the coherent pair. The fragment worker owns the full result.
  if (preview) return;
  while (w.reps < w.q.reps && w.start + (w.reps + 1) * w.q.dftlen <= count) {
    c16_t *samples = (c16_t *)(iq + w.start + w.reps * w.q.dftlen);
    if (w.early && w.reps < 2 && w.q.N_ZC == 139) {
      memset(w.solo[0][0],0,139 * sizeof(c16_t));
      combine_rep(&w.q,samples,w.solo[0][0]);
      for (int k = 0; k < 139; ++k) w.fd[0][0][k] = c16add(w.fd[0][0][k],w.solo[0][0][k]);
      time_stats_t stats = {0};
      w.model.rx_prach = &stats;
      w.model.prach_buf = w.solo;
      rx_prach_out_t single = rx_nr_prach(&w.model,0);
      w.model.prach_buf = w.fd;
      if (!w.reps) w.first = single;
      else if (nr_b210_plan_detect && single.max_preamble == w.first.max_preamble
               && single.max_preamble_delay == w.first.max_preamble_delay
               && abs((int)single.max_preamble_delay_raw - (int)w.first.max_preamble_delay_raw) <= 1) {
        const int energy = single.max_preamble_energy < w.first.max_preamble_energy ? single.max_preamble_energy : w.first.max_preamble_energy;
        nr_b210_plan_detect(tick,single.max_preamble,single.max_preamble_delay,energy - 30);
      }
    } else combine_rep(&w.q,samples,w.fd[0][oc]);
    ++w.reps;
  }
  if (w.reps != w.q.reps) return;
  time_stats_t local_stats = {0};
  w.model.rx_prach = &local_stats;
  const int64_t begin = prach_monotonic_us();
  rx_prach_out_t result = rx_nr_prach(&w.model, oc);
  const int64_t end = prach_monotonic_us();
  pthread_mutex_lock(&fragment_lock);
  if (oc == 0 && !stream.verify)
    verify_ro0(w.generation, tick, false, w.fd[0][0], result);
  const bool verified = stream.verify && !stream.disabled && stream.active && w.generation == stream.generation;
  if (stream.active && w.generation == stream.generation) {
    stream.done[oc].tick = tick;
    stream.done[oc].generation = w.generation;
    stream.done[oc].result = result;
    stream.done[oc].enter_us = begin;
    stream.done[oc].detect_us = end;
    memcpy(stream.done[oc].fd, w.fd[0][oc], sizeof(stream.done[oc].fd));
  }
  pthread_mutex_unlock(&fragment_lock);
  extern void nr_b210_plan_detect(int64_t,int,int,int) __attribute__((weak));
  if (verified && oc == 0 && nr_b210_plan_detect)
    nr_b210_plan_detect(tick,result.max_preamble,result.max_preamble_delay,result.max_preamble_energy);
}

void nr_b210_prach_preview(int64_t tick, const int32_t *iq, int count)
{
  process_b210_prach_fragment(tick, iq, count, 0, true);
}

void nr_b210_prach_fragment(int64_t tick, const int32_t *iq, int count, int oc)
{
  process_b210_prach_fragment(tick, iq, count, oc, false);
}

void rx_nr_prach_parallel(prach_item_t *p, RU_t *ru)
{
  static _Thread_local int checked;
  if (checked < 0) {
    rx_nr_prach_ru(p, ru->common.rxdata, ru->nr_frame_parms, ru->N_TA_offset, ru->gNB_list[0]->enable_analog_das);
    return;
  }
  const int count = p->pdu.num_prach_ocas;
  const int duration = get_nr_prach_duration(p->pdu.prach_format);
  const bool eligible = count == 3 && p->nb_rx == 1 && p->slot == 19 && p->pdu.prach_start_symbol == 0
      && p->prach_sequence_length && !p->restricted_set && getenv("OAI_B210_STREAM_PRACH");
  unsigned verification_generation = 0;
  int reuse = 0;
  if (eligible && !stream.disabled) {
    pthread_mutex_lock(&fragment_lock);
    const prach_item_t *m = &stream.model;
    const bool one_root = p->pdu.num_cs > 0 && 139 / p->pdu.num_cs >= b210_ra_preamble_count();
    bool same = stream.active && one_root && m->mu == p->mu && m->numerology_index == p->numerology_index
             && m->msg1_frequencystart == p->msg1_frequencystart && m->rootSequenceIndex == p->rootSequenceIndex
             && m->pdu.prach_format == p->pdu.prach_format && m->pdu.num_cs == p->pdu.num_cs
             && stream.ta == ru->N_TA_offset && !memcmp(stream.root, p->Xu[0], 139 * sizeof(c16_t));
    for (int oc = 0; oc < count; ++oc) {
      prach_ru_params_t q = get_prach_ru_params(p, oc * duration, ru->nr_frame_parms);
      const prach_ru_params_t *old = &stream.params[oc];
      same = same && old->Ncp == q.Ncp && old->k == q.k && old->dftlen == q.dftlen && old->reps == q.reps
                  && old->sample_offset_slot == q.sample_offset_slot && old->N_ZC == q.N_ZC;
      stream.params[oc] = q;
    }
    if (same && p->packet_clock[1]) {
      if (!stream.verify)
        verification_generation = stream.generation;
      for (int oc = 0; oc < count; ++oc) {
        if (stream.done[oc].generation != stream.generation || stream.done[oc].tick != p->packet_clock[0]) continue;
        memcpy(p->prach_buf[0][oc], stream.done[oc].fd, sizeof(stream.done[oc].fd));
        p->occasions[oc].result = stream.done[oc].result;
        p->occasions[oc].enter_us = stream.done[oc].enter_us;
        p->occasions[oc].detect_us = stream.done[oc].detect_us;
        reuse |= 1 << oc;
      }
    } else if (one_root && !same) {
      stream.model = *p;
      stream.ta = ru->N_TA_offset;
      memcpy(stream.root, p->Xu[0], 139 * sizeof(c16_t));
      stream.active = true;
      ++stream.generation;
      stream.verify = 0;
    } else if (!one_root) {
      stream.active = false;
      memset(stream.done, 0, sizeof(stream.done));
    }
    const bool verified = stream.verify;
    pthread_mutex_unlock(&fragment_lock);
    if (reuse) {
      if (!verified) checked = 0;
      static unsigned reports;
      if (reports++ < 32) LOG_I(PHY,"PRACH_STREAM tick=%ld mask=%x before_last_us=%ld\n",p->packet_clock[0],reuse,
            p->packet_clock[2]-p->occasions[__builtin_ctz((unsigned)reuse)].detect_us);
    }
  }
  prach_worker_t jobs[NUMBER_OF_NR_RU_PRACH_OCCASIONS_MAX];
  const prach_item_t input = *p;
  task_ans_t done;
  init_task_ans(&done, count);
  start_meas(p->rx_prach);
  for (int oc = 0; oc < count; ++oc) {
    if (reuse & (1 << oc)) { completed_task_ans(&done); continue; }
    jobs[oc] = (prach_worker_t){p, ru, &input, oc, p->pdu.prach_start_symbol + oc * duration, &done};
    if (oc + 1 == count)
      transform_and_detect(&jobs[oc]);
    else
      pushTpool(ru->threadPool, (task_t){.func = transform_and_detect, .args = &jobs[oc]});
  }
  join_task_ans(&done);
  stop_meas(p->rx_prach);
  if (!checked) {
    /* Compare both implementations on the very same captured samples. */
    prach_item_t reference = *p;
    reference.prach_buf = calloc_or_fail(p->nb_rx, sizeof(*p->prach_buf));
    rx_nr_prach_ru(&reference, ru->common.rxdata, ru->nr_frame_parms, ru->N_TA_offset, ru->gNB_list[0]->enable_analog_das);
    bool equal = true;
    for (int oc = 0; oc < count; ++oc) {
      const rx_prach_out_t r = rx_nr_prach(&reference, oc);
      equal &= memcmp(reference.prach_buf[0][oc], p->prach_buf[0][oc],
                      (p->prach_sequence_length ? 139U : 839U) * sizeof(c16_t)) == 0;
      equal &= memcmp(&r, &p->occasions[oc].result, sizeof(r)) == 0;
    }
    if (reuse) { pthread_mutex_lock(&fragment_lock); stream.verify = equal; stream.disabled = !equal; pthread_mutex_unlock(&fragment_lock); }
    checked = equal ? 1 : -1;
    LOG_I(PHY, "B210 parallel PRACH comparison: %s (%d occasions)\n", equal ? "match" : "mismatch", count);
    if (!equal)
      memcpy(p->prach_buf, reference.prach_buf, p->nb_rx * sizeof(*p->prach_buf));
    free(reference.prach_buf);
  }
  if (verification_generation && !reuse && checked > 0) {
    pthread_mutex_lock(&fragment_lock);
    verify_ro0(verification_generation, p->packet_clock[0], true, p->prach_buf[0][0], p->occasions[0].result);
    pthread_mutex_unlock(&fragment_lock);
  }
  p->parallel_results = checked > 0;
}

void rx_nr_prach_ru(prach_item_t *p, int32_t **rxdata, NR_DL_FRAME_PARMS *fp, int N_TA_offset, bool das)
{
  int N_dur = get_nr_prach_duration(p->pdu.prach_format);
  LOG_D(NR_PHY_RACH, "%d.%d try to decode %d occasions \n", p->frame, p->slot, p->pdu.num_prach_ocas);
  for (int prach_oc = 0; prach_oc < p->pdu.num_prach_ocas; prach_oc++) {
    int prachStartSymbol = p->pdu.prach_start_symbol + prach_oc * N_dur;
    // comment FK: the standard 38.211 section 5.3.2 has one extra term +14*N_RA_slot. This is because there prachStartSymbol is
    // given wrt to start of the 15kHz slot or 60kHz slot. Here we work slot based, so this function is anyway only called in slots
    // where there is PRACH. Its up to the MAC to schedule another PRACH PDU in the case there are there N_RA_slot \in {0,1}.
    rx_nr_prach_ru_internal(p, prachStartSymbol, prach_oc, rxdata, fp, N_TA_offset, das);
  }
}

void rx_nr_prach_ru_rep(prach_item_t *p,
                        int32_t **rxdata,
                        NR_DL_FRAME_PARMS *fp,
                        int N_TA_offset,
                        int rep,
                        int prachOccasion,
                        c16_t (*rxsigF)[NR_PRACH_SEQ_LEN_L])
{
  int N_dur = get_nr_prach_duration(p->pdu.prach_format);
  int prachStartSymbol = p->pdu.prach_start_symbol + prachOccasion * N_dur;
  prach_ru_params_t params = get_prach_ru_params(p, prachStartSymbol, fp);
  rx_nr_prach_ru_internal_rep(p, 0, rxdata, fp, N_TA_offset, rep, &params, rxsigF);
}

rx_prach_out_t rx_nr_prach(const prach_item_t *in, int occasion)
{
  rx_prach_out_t out = {};
  uint16_t preamble_index0 = 0;
  uint16_t numshift = 0;
  int first_nonzero_root_idx = 0;
  bool new_dft = false;
  int log2_ifft_size = 10;

  const int nb_rx = in->nb_rx;
  const int NCS = in->pdu.num_cs;
  const int prach_fmt = in->pdu.prach_format;
  const int N_ZC = in->prach_sequence_length == 0 ? 839 : 139;

  LOG_D(NR_PHY_RACH,
        "L1 PRACH RX: rooSequenceIndex %d, numRootSeqeuences %d, NCS %d, N_ZC %d, format %d \n",
        in->rootSequenceIndex,
        in->numrootSequenceIndex,
        NCS,
        N_ZC,
        prach_fmt);

  if (LOG_DEBUGFLAG(DEBUG_PRACH)) {
    if ((in->frame & 1023) < 20)
      LOG_D(PHY, "PRACH (gNB) : running rx_prach for slot %d, rootSequenceIndex %d\n", in->slot, in->rootSequenceIndex);
  }

  start_meas(in->rx_prach);

  const uint16_t *prach_root_sequence_map =
      in->prach_sequence_length == 0 ? prach_root_sequence_map_0_3 : prach_root_sequence_map_abc;

  // PDP is oversampled, e.g. 1024 sample instead of 839
  // Adapt the NCS (zero-correlation zones) with oversampling factor e.g. 1024/839
  int NCS2 = N_ZC == 839 ? (NCS << 10) / 839 : (NCS << 8) / 139;

  if (NCS2 == 0)
    NCS2 = N_ZC;

  int preamble_offset = 0, preamble_offset_old = 99;

  int16_t preamble_shift = 0;
  const int dft_sz = N_ZC == 839 ? 1024 : 256;
  int32_t prach_ifft[dft_sz] __attribute__((aligned(32)));
  const int preamble_count = b210_ra_preamble_count();
  for (int preamble_index = 0; preamble_index < preamble_count; preamble_index++) {
    if (LOG_DEBUGFLAG(DEBUG_PRACH)) {
      int en = dB_fixed(signal_energy((int32_t *)in->prach_buf[0][occasion], N_ZC == 839 ? 840 : 140));
      if (en > 60)
        LOG_D(PHY, "frame %d, slot %d : Trying preamble %d \n", in->frame, in->slot, preamble_index);
    }
    if (in->restricted_set == 0) {
      // This is the relative offset in the root sequence table (5.7.2-4 from 36.211) for the given preamble index
      preamble_offset = ((NCS==0)? preamble_index : (preamble_index/(N_ZC/NCS)));

      if (preamble_offset != preamble_offset_old) {
        preamble_offset_old = preamble_offset;
        new_dft = true;
        // This is the \nu corresponding to the preamble index
        preamble_shift  = 0;
      } else {
        preamble_shift -= NCS;

        if (preamble_shift < 0)
          preamble_shift += N_ZC;
      }
    } else { // This is the high-speed case
      new_dft = false;
      uint16_t nr_du[NR_PRACH_SEQ_LEN_L - 1];
      nr_fill_du(N_ZC, prach_root_sequence_map, nr_du);
      // set preamble_offset to initial rootSequenceIndex and look if we need more root sequences for this
      // preamble index and find the corresponding cyclic shift
      // Check if all shifts for that root have been processed
      int n_shift_ra = 0, n_shift_ra_bar, d_start = 0;
      if (preamble_index0 == numshift) {
        bool not_found = true;
        new_dft = true;
        preamble_index0 -= numshift;
        while (not_found) {
          // current root depending on rootSequenceIndex
          int index = (in->rootSequenceIndex + preamble_offset) % N_ZC;
          int u = nr_du[prach_root_sequence_map[index]];
          uint16_t n_group_ra = 0;

          if (u < (N_ZC / 3) && u >= NCS) {
            n_shift_ra = u / NCS;
            d_start = (u << 1) + (n_shift_ra * NCS);
            n_group_ra = N_ZC / d_start;
            n_shift_ra_bar = max(0, (N_ZC - (u << 1) - (n_group_ra * d_start)) / N_ZC);
          } else if (u >= (N_ZC / 3) && u <= ((N_ZC - NCS) >> 1)) {
            n_shift_ra = (N_ZC - (u << 1)) / NCS;
            d_start = N_ZC - (u << 1) + (n_shift_ra * NCS);
            n_group_ra = u / d_start;
            n_shift_ra_bar = min(n_shift_ra, max(0, (u - (n_group_ra * d_start)) / NCS));
          } else {
            n_shift_ra = 0;
            n_shift_ra_bar = 0;
          }

          // This is the number of cyclic shifts for the current root u
          numshift = (n_shift_ra * n_group_ra) + n_shift_ra_bar;
          // skip to next root and recompute parameters if numshift==0
          numshift > 0 ? not_found = false : preamble_offset++;
        }
      }

      if (n_shift_ra>0)
        preamble_shift = -(d_start * (preamble_index0 / n_shift_ra)
                           + (preamble_index0 % n_shift_ra) * NCS); // minus because the channel is h(t -\tau + Cv)
      else
        preamble_shift = 0;

      if (preamble_shift < 0)
        preamble_shift+=N_ZC;

      preamble_index0++;

      if (preamble_index == 0)
        first_nonzero_root_idx = preamble_offset;
    }

    // Compute DFT of RX signal (conjugate in->rxsigF[occasion], results in conjugate output) for each new rootSequenceIndex
    if (LOG_DEBUGFLAG(DEBUG_PRACH)) {
      int en = dB_fixed(signal_energy((int32_t *)in->prach_buf[0][occasion], 840));
      if (en>60)
        LOG_D(PHY,
              "frame %d, slot %d : preamble index %d, NCS %d, N_ZC/NCS %d: offset %d, preamble shift %d , en %d)\n",
              in->frame,
              in->slot,
              preamble_index,
              NCS,
              N_ZC / NCS,
              preamble_offset,
              preamble_shift,
              en);
    }

    LOG_D(NR_PHY_RACH,
          "PRACH RX preamble_index %d, preamble_offset %d, preamb shift %d new dft %d\n",
          preamble_index,
          preamble_offset,
          preamble_shift,
          new_dft);

    if (new_dft) {
      new_dft = false;

      c16_t *Xu = in->Xu[preamble_offset - first_nonzero_root_idx];
      LOG_D(PHY,"PRACH RX new dft preamble_offset-first_nonzero_root_idx %d\n",preamble_offset-first_nonzero_root_idx);

      memset(prach_ifft, 0, sizeof(prach_ifft));
      if (LOG_DUMPFLAG(DEBUG_PRACH)) {
        LOG_M("prach_rxF0.m", "prach_rxF0", in->prach_buf[0][occasion], N_ZC, 1, 1);
        LOG_M("prach_rxF1.m", "prach_rxF1", in->prach_buf[1][occasion], 6144, 1, 1);
      }
      c16_t prachF[dft_sz] __attribute__((aligned(32)));
      for (int aa = 0; aa < nb_rx; aa++) {
        // Do componentwise product with Xu* on each antenna
        for (int offset = 0; offset < N_ZC; offset++) {
          prachF[offset] = c16MulConjShift(Xu[offset], in->prach_buf[aa][occasion][offset], 15);
        }
        memset(prachF + N_ZC, 0, sizeof(*prachF) * (dft_sz - N_ZC));
        // Now do IFFT of size 1024 (N_ZC=839) or 256 (N_ZC=139)
        c16_t prach_ifft_tmp[dft_sz] __attribute__((aligned(32)));
        idft(get_idft(dft_sz), (int16_t *)prachF, (int16_t *)prach_ifft_tmp, 1);
        // compute energy and accumulate over receive antennas
        for (int i = 0; i < dft_sz; i++)
          prach_ifft[i] += squaredMod(prach_ifft_tmp[i]);

        if (LOG_DUMPFLAG(DEBUG_PRACH)) {
          if (aa == 0)
            LOG_M("prach_rxF_comp0.m","prach_rxF_comp0", prachF, 1024, 1, 1);
          if (aa == 1)
            LOG_M("prach_rxF_comp1.m","prach_rxF_comp1", prachF, 1024, 1, 1);
        }

      } // antennas_rx

      // Normalization of energy over ifft and receive antennas
      if (N_ZC == 839) {
        log2_ifft_size = 10;
        for (int i = 0; i < 1024; i++)
          prach_ifft[i] = (prach_ifft[i]>>log2_ifft_size)/nb_rx;
      } else {
        log2_ifft_size = 8;
        for (int i = 0; i < 256; i++)
          prach_ifft[i] = (prach_ifft[i]>>log2_ifft_size)/nb_rx;
      }

    } // new dft

    // check energy in nth time shift, for

    int preamble_shift2 = preamble_shift == 0 ? 0 : (preamble_shift << log2_ifft_size) / N_ZC;

    for (int i = 0; i < NCS2; i++) {
      const int peak_bin = preamble_shift2 + i;
      const int levdB = dB_fixed_times10(prach_ifft[peak_bin]);
      if (levdB > out.max_preamble_energy || (levdB == out.max_preamble_energy && out.max_preamble_delay_raw > i)) {
        LOG_D(NR_PHY_RACH, "preamble_index %d, delay %d en %d dB > %d dB\n", preamble_index, i, levdB, out.max_preamble_energy);
        out.max_preamble_energy = levdB;
        out.max_preamble_delay_raw = i;
        out.max_preamble = preamble_index;
      }
    }
  } // preamble_index

  // The conversion from raw PRACH delay to TA value is done here.
  // It is normalized to the 30.72 Ms/s, considering the numerology, N_RB and the sampling rate
  // See table 6.3.3.1 -1 and -2 in 38211.

  // Format 0, 1, 2: 24576 samples @ 30.72 Ms/s, 98304 samples @ 122.88 Ms/s
  // By solving:
  // max_preamble_delay * ( (24576*(fs/30.72M)) / 1024 ) / fs = TA * 16 * 64 / 2^mu * Tc

  // Format 3: 6144 samples @ 30.72 Ms/s, 24576 samples @ 122.88 Ms/s
  // By solving:
  // max_preamble_delay * ( (6144*(fs/30.72M)) / 1024 ) / fs = TA * 16 * 64 / 2^mu * Tc

  // Format >3: 2048/2^mu samples @ 30.72 Ms/s, 2048/2^mu * 4 samples @ 122.88 Ms/s
  // By solving:
  // max_preamble_delay * ( (2048/2^mu*(fs/30.72M)) / 256 ) / fs = TA * 16 * 64 / 2^mu * Tc
  const uint32_t raw_delay = out.max_preamble_delay_raw;
  const int mu = in->numerology_index;
  if (in->prach_sequence_length == 0) {
    const uint32_t mu_scale = 1U << mu;

    if (prach_fmt == 0 || prach_fmt == 1 || prach_fmt == 2)
      out.max_preamble_delay = (raw_delay * 3U * mu_scale + 1U) / 2U;
    else if (prach_fmt == 3)
      out.max_preamble_delay = (raw_delay * 3U * mu_scale + 4U) / 8U;
  } else {
    out.max_preamble_delay = (raw_delay + 1U) / 2U;
  }

  stop_meas(in->rx_prach);
  return out;
}
