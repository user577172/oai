/*
 * SPDX-License-Identifier: LicenseRef-CSSL-1.0
 */

/*!
 * \brief Implements DCI encoding and PDCCH TX procedures (38.212/38.213/38.214). V15.4.0 2019-01.
 */


#include "nr_dci.h"
#include "PHY/MODULATION/phy_ofdm_mod.h"
#include "nr_dlsch.h"
#include "nr_sch_dmrs.h"
#include "PHY/MODULATION/nr_modulation.h"
#include "common/utils/nr/nr_common.h"
#include "SCHED_NR/sched_nr.h"

//#define DEBUG_PDCCH_DMRS
//#define DEBUG_DCI
//#define DEBUG_CHANNEL_CODING

// Modulated control-channel pilots on the initial 24-PRB carrier.
static c16_t b210_pdcch_dmrs[20][14][80] __attribute__((aligned(32)));
static int b210_pdcch_id = -1;
void nr_b210_prime_pdcch_dmrs(int pci)
{
  if (__atomic_load_n(&b210_pdcch_id, __ATOMIC_ACQUIRE) >= 0) return;
  for (int slot = 0; slot < 20; ++slot) {
    for (int sym = 0; sym < 14; ++sym) {
      const uint32_t *gold = nr_gold_pdcch(24, 14, pci, slot, sym);
      nr_modulation(gold, 144, DMRS_MOD_ORDER, (int16_t *)b210_pdcch_dmrs[slot][sym]);
    }
  }
  __atomic_store_n(&b210_pdcch_id, pci, __ATOMIC_RELEASE);
}

static void nr_pdcch_scrambling(uint32_t *in, uint32_t size, uint32_t Nid, uint32_t scrambling_RNTI, uint32_t *out)
{
  int roundedSz = ((size + 31) / 32);
  uint32_t *seq = gold_cache((scrambling_RNTI << 16) + Nid, roundedSz);
  LOG_D(NR_PHY_DCI, "PDCCH scrambling_RNTI %x \n", scrambling_RNTI);
  for (int i = 0; i < roundedSz; i++)
    out[i] = in[i] ^ seq[i];
}

static inline uint16_t get_dci_ant_port_index(const nfapi_v4_pdcch_pdu_parameters_t *p, int dci_index)
{
  uint16_t dci_ant_idx = 0;
  for (uint_fast16_t i = 0; i < p->numSpatialStreams; i++) {
    if (dci_index == p->dci_spatialStreamIndices[i].dci_index) {
      // Return at first find because DCIs use only one antenna port at the moment
      dci_ant_idx = p->dci_spatialStreamIndices[i].spatial_stream_index;
      break;
    }
  }
  return dci_ant_idx;
}

static inline void mark_prb(uint64_t *prb_mask, int prb_mask_words, int symbol, int prb)
{
  uint64_t *symbol_mask = prb_mask + symbol * prb_mask_words;
  symbol_mask[prb >> 6] |= UINT64_C(1) << (prb & 63);
}

static inline bool prb_marked(const uint64_t *prb_mask, int prb)
{
  return (prb_mask[prb >> 6] >> (prb & 63)) & 0x1;
}

static void generate_control(PHY_VARS_gNB *gNB,
                     const nfapi_nr_dl_tti_pdcch_pdu_rel15_t *pdcch_pdu_rel15,
                     NR_DL_FRAME_PARMS *frame_parms,
                     int slot,
                     int prb_mask_words, c16_t *private_grid, bool beam_only)
{
  /* DCIs in one PDU can go to different antenna ports (dci_spatial_stream_index below), so
     the mask is per port: rotating them all on port 0 would leave the others unrotated and
     rotate port 0 over PRBs that are not its own. Sized by the highest index actually used,
     which is 1 entry in the common single-port case. */
  uint16_t max_ant_idx = 0;
  for (int d = 0; d < pdcch_pdu_rel15->numDlDci; d++) {
    const nfapi_nr_dl_dci_pdu_t *dp = &pdcch_pdu_rel15->dci_pdu[d];
    const uint16_t idx = get_first_ant_idx(gNB->enable_analog_das,
                                           frame_parms->nb_antennas_tx / gNB->common_vars.num_beams_period,
                                           dp->precodingAndBeamforming.prgs_list[0].dig_bf_interface_list[0].beam_idx,
                                           get_dci_ant_port_index(&pdcch_pdu_rel15->param_v4, d));
    if (idx > max_ant_idx)
      max_ant_idx = idx;
  }
  const int n_ant_mask = max_ant_idx + 1;
  uint64_t local_phase_comp_prb_mask[n_ant_mask][frame_parms->symbols_per_slot][prb_mask_words];
  memset(local_phase_comp_prb_mask, 0, sizeof(local_phase_comp_prb_mask));
  // fill reg list per symbol
  int reg_list[MAX_DCI_CORESET][NR_MAX_PDCCH_AGG_LEVEL * NR_NB_REG_PER_CCE];
  nr_fill_reg_list(reg_list, pdcch_pdu_rel15);
  // compute rb_offset and n_prb based on frequency allocation
  int n_rb, cset_start;
  get_coreset_rballoc(pdcch_pdu_rel15->FreqDomainResource, &n_rb, &cset_start);
  int additional_offset = 0;
  // first common RB of the first group of 6 PRBs has common RB index equal to 6 * ⌈BWP_start / 6⌉
  if (pdcch_pdu_rel15->CoreSetType == 1)
    additional_offset = (pdcch_pdu_rel15->BWPStart + 5) / 6 * 6 - pdcch_pdu_rel15->BWPStart;
  int rb_offset = cset_start + additional_offset;
  uint16_t cset_start_sc = (pdcch_pdu_rel15->BWPStart + rb_offset) * NR_NB_SC_PER_RB;
  int idx1 = pdcch_pdu_rel15->StartSymbolIndex+pdcch_pdu_rel15->DurationSymbols;
  int idx2 = (((n_rb + rb_offset + pdcch_pdu_rel15->BWPStart) * 3) + 15) & ~15;
  c16_t mod_dmrs[idx1][idx2] __attribute__((aligned(16)));

  for (int d = 0; d < pdcch_pdu_rel15->numDlDci; d++) {
    /*The coreset is initialised
     * in frequency: the first subcarrier is obtained by adding the first CRB overlapping the SSB and the rb_offset for coreset 0
     * or the rb_offset for other coresets
     * in time: by its first slot and its first symbol*/
    const nfapi_nr_dl_dci_pdu_t *dci_pdu = &pdcch_pdu_rel15->dci_pdu[d];

    uint32_t cset_start_symb = pdcch_pdu_rel15->StartSymbolIndex;
    uint32_t cset_nsymb = pdcch_pdu_rel15->DurationSymbols;
    int dci_idx = 0;
    // multi-beam number (for concurrent beams)
    uint16_t symb_bitmap = SL_to_bitmap(cset_start_symb, pdcch_pdu_rel15->DurationSymbols);
    uint16_t beam_id = dci_pdu->precodingAndBeamforming.prgs_list[0].dig_bf_interface_list[0].beam_idx;
    uint16_t dci_spatial_stream_index = get_first_ant_idx(gNB->enable_analog_das,
                                                          frame_parms->nb_antennas_tx / gNB->common_vars.num_beams_period,
                                                          beam_id,
                                                          get_dci_ant_port_index(&pdcch_pdu_rel15->param_v4, d));

    if (!private_grid) beam_index_allocation(beam_id,
                          dci_spatial_stream_index,
                          1, // Only one antenna port for DCI
                          frame_parms->symbols_per_slot,
                          slot,
                          symb_bitmap,
                          frame_parms->nb_antennas_tx,
                          gNB->common_vars.beam_id);
    if (beam_only) return;

    LOG_D(NR_PHY_DCI, "pdcch: Coreset rb_offset %d, nb_rb %d BWP Start %d\n", rb_offset, n_rb, pdcch_pdu_rel15->BWPStart);
    LOG_D(NR_PHY_DCI,
          "pdcch: Coreset starting subcarrier %d on symbol %d (%d symbols)\n",
          cset_start_sc,
          cset_start_symb,
          cset_nsymb);
    // DMRS length is per OFDM symbol
    uint32_t dmrs_length = (n_rb+pdcch_pdu_rel15->BWPStart)*6; //2(QPSK)*3(per RB)*6(REG per CCE)
    uint32_t encoded_length = dci_pdu->AggregationLevel*108; //2(QPSK)*9(per RB)*6(REG per CCE)
    if (dci_pdu->RNTI != 0xFFFF)
      LOG_D(NR_PHY_DCI,
            "DL_DCI : rb_offset %d, nb_rb %d, DMRS length per symbol %d\t DCI encoded length %d (precoder_granularity %d, "
            "reg_mapping %d), Scrambling_Id %d, ScramblingRNTI %x, PayloadSizeBits %d AggregationLevel %d\n",
            rb_offset,
            n_rb,
            dmrs_length,
            encoded_length,
            pdcch_pdu_rel15->precoderGranularity,
            pdcch_pdu_rel15->CceRegMappingType,
            dci_pdu->ScramblingId,
            dci_pdu->ScramblingRNTI,
            dci_pdu->PayloadSizeBits,
            dci_pdu->AggregationLevel);
    dmrs_length += rb_offset*6; // To accommodate more DMRS symbols in case of rb offset
      
    /// DMRS QPSK modulation
    for (int symb = cset_start_symb; symb < cset_start_symb + pdcch_pdu_rel15->DurationSymbols; symb++) {
      const uint32_t *gold = nr_gold_pdcch(frame_parms->N_RB_DL, frame_parms->symbols_per_slot, dci_pdu->ScramblingId, slot, symb);
      if (frame_parms->N_RB_DL == 24 && frame_parms->symbols_per_slot == 14 && slot < 20
          && dmrs_length <= 144 && dci_pdu->ScramblingId == __atomic_load_n(&b210_pdcch_id,__ATOMIC_ACQUIRE))
        memcpy(mod_dmrs[symb], b210_pdcch_dmrs[slot][symb], (dmrs_length / 2) * sizeof(c16_t));
      else
        nr_modulation(gold, dmrs_length, DMRS_MOD_ORDER, (int16_t *)mod_dmrs[symb]); // Qm = 2 as DMRS is QPSK modulated

#ifdef DEBUG_PDCCH_DMRS
      if(dci_pdu->RNTI!=0xFFFF) {
        for (int i=0; i<dmrs_length>>1; i++)
          printf("symb %d i %d %p gold seq 0x%08x mod_dmrs %d %d\n",
                 symb,
                 i,
                 &gold_pdcch_dmrs[symb][i >> 5],
                 gold_pdcch_dmrs[symb][i >> 5],
                 mod_dmrs[symb][i].r,
                 mod_dmrs[symb][i].i);
      }
#endif
    }
    
    /// DCI payload processing
    // CRC attachment + Scrambling + Channel coding + Rate matching
    uint32_t encoder_output[NR_MAX_DCI_SIZE_DWORD];

    uint16_t n_RNTI = dci_pdu->RNTI;
    uint16_t Nid    = dci_pdu->ScramblingId;
    uint16_t scrambling_RNTI = dci_pdu->ScramblingRNTI;

    polar_encoder_fast((uint64_t*)dci_pdu->Payload, (void*)encoder_output, n_RNTI, 1, 
                       NR_POLAR_DCI_MESSAGE_TYPE, dci_pdu->PayloadSizeBits, dci_pdu->AggregationLevel);
#ifdef DEBUG_CHANNEL_CODING
//debug dump dci
    printf("polar rnti %x,length %d, L %d\n",n_RNTI, dci_pdu->PayloadSizeBits,pdcch_pdu_rel15->dci_pdu->AggregationLevel);
    printf("DCI PDU: [0]->0x%lx \t [1]->0x%lx\n",
	   ((uint64_t*)dci_pdu->Payload)[0], ((uint64_t*)dci_pdu->Payload)[1]);
    printf("Encoded Payload (length:%u dwords):\n", encoded_length>>5);
    
    for (int i=0; i<encoded_length>>5; i++)
      printf("[%d]->0x%08x \t", i,encoder_output[i]);    

    printf("\n");
#endif
    /// Scrambling
    uint32_t scrambled_output[NR_MAX_DCI_SIZE_DWORD]= {0};
    nr_pdcch_scrambling(encoder_output, encoded_length, Nid, scrambling_RNTI, scrambled_output);
#ifdef DEBUG_CHANNEL_CODING
    printf("scrambled output: [0]->0x%08x \t [1]->0x%08x \t [2]->0x%08x \t [3]->0x%08x\t [4]->0x%08x\t [5]->0x%08x\t \
[6]->0x%08x \t [7]->0x%08x \t [8]->0x%08x \t [9]->0x%08x\t [10]->0x%08x\t [11]->0x%08x\n",
	   scrambled_output[0], scrambled_output[1], scrambled_output[2], scrambled_output[3], scrambled_output[4],scrambled_output[5],
	   scrambled_output[6], scrambled_output[7], scrambled_output[8], scrambled_output[9], scrambled_output[10],scrambled_output[11] );
#endif
    /// QPSK modulation
    c16_t mod_dci[NR_MAX_DCI_SIZE / 2] __attribute__((aligned(16)));
    nr_modulation(scrambled_output, encoded_length, DMRS_MOD_ORDER, (int16_t *)mod_dci); // Qm = 2 as DMRS is QPSK modulated
#ifdef DEBUG_DCI
    
    for (int i=0; i<encoded_length>>1; i++)
      printf("i %d mod_dci %d %d\n", i, mod_dci[i].r, mod_dci[i].i);

#endif

    /// Resource mapping
    uint16_t amp = gNB->TX_AMP;
    c16_t *txdataF = private_grid ? private_grid : gNB->common_vars.txdataF[dci_spatial_stream_index];

    int num_regs = dci_pdu->AggregationLevel * NR_NB_REG_PER_CCE / pdcch_pdu_rel15->DurationSymbols;
    /*Mapping the encoded DCI along with the DMRS */
    for(int symbol_idx = 0; symbol_idx < pdcch_pdu_rel15->DurationSymbols; symbol_idx++) {
      // allocating rbs per symbol
      for (int reg_count = 0; reg_count < num_regs; reg_count++) {
        int k = cset_start_sc + reg_list[d][reg_count] * NR_NB_SC_PER_RB;
        LOG_D(NR_PHY_DCI, "REG %d k %d\n", reg_list[d][reg_count], k);

        int l = cset_start_symb + symbol_idx;

        // dmrs index depends on reference point for k according to 38.211 7.4.1.3.2
        int dmrs_idx;
        if (pdcch_pdu_rel15->CoreSetType == NFAPI_NR_CSET_CONFIG_PDCCH_CONFIG)
          dmrs_idx = (reg_list[d][reg_count] + pdcch_pdu_rel15->BWPStart + rb_offset) * 3;
        else
          dmrs_idx = (reg_list[d][reg_count] + rb_offset) * 3;
        const int reg_prb = pdcch_pdu_rel15->BWPStart + reg_list[d][reg_count] + rb_offset;

        int k_prime = 0;

        for (int m = 0; m < NR_NB_SC_PER_RB; m++) {
          if (m == (k_prime << 2) + 1) { // DMRS if not already mapped
            txdataF[l * frame_parms->ofdm_symbol_size + k] = c16mulRealShift(mod_dmrs[l][dmrs_idx], amp, 15);

#ifdef DEBUG_PDCCH_DMRS
            LOG_I(NR_PHY_DCI,
                  "PDCCH DMRS %d: l %d position %d => (%d,%d)\n",
                  dmrs_idx,
                  l,
                  k,
                  txdataF[l * frame_parms->ofdm_symbol_size + k].r,
                  txdataF[l * frame_parms->ofdm_symbol_size + k].i);
#endif

            dmrs_idx++;
            k_prime++;

          } else { // DCI payload
            txdataF[l * frame_parms->ofdm_symbol_size + k] = c16mulRealShift(mod_dci[dci_idx], amp, 15);
            dci_idx++;
          }

          k++;
        } // m
        if (gNB->phase_comp)
          mark_prb(&local_phase_comp_prb_mask[dci_spatial_stream_index][0][0], prb_mask_words, l, reg_prb);
      } // reg_count
    } // symbol_idx

    LOG_D(NR_PHY_DCI,
          "DCI: payloadSize = %d | payload = %llx\n",
          dci_pdu->PayloadSizeBits,
          *(unsigned long long *)dci_pdu->Payload);
  } // for (int d=0;d<pdcch_pdu_rel15->numDlDci;d++)

  if (!gNB->phase_comp)
    return;

  const int symb_offset = (slot % frame_parms->slots_per_subframe) * frame_parms->symbols_per_slot;
  for (int ant = 0; ant < n_ant_mask; ant++) {
    c16_t *txdataF = private_grid ? private_grid : gNB->common_vars.txdataF[ant];
    for (int symbol = pdcch_pdu_rel15->StartSymbolIndex;
         symbol < pdcch_pdu_rel15->StartSymbolIndex + pdcch_pdu_rel15->DurationSymbols;
         symbol++) {
      uint64_t *local_symbol_mask = &local_phase_comp_prb_mask[ant][symbol][0];
      int prb = 0;
      while (prb < frame_parms->N_RB_DL) {
        while (prb < frame_parms->N_RB_DL && !prb_marked(local_symbol_mask, prb))
          prb++;
        const int start_prb = prb;
        while (prb < frame_parms->N_RB_DL && prb_marked(local_symbol_mask, prb))
          prb++;
        if (prb > start_prb) {
          c16_t *this_symbol = txdataF + symbol * frame_parms->ofdm_symbol_size + start_prb * NR_NB_SC_PER_RB;
          const c16_t rot = frame_parms->symbol_rotation[0][symb_offset + symbol];
          rotate_cpx_vector(this_symbol, rot, this_symbol, (prb - start_prb) * NR_NB_SC_PER_RB, 15);
        }
      }
    }
  }
}

void nr_generate_dci(PHY_VARS_gNB *g, const nfapi_nr_dl_tti_pdcch_pdu_rel15_t *p, NR_DL_FRAME_PARMS *fp, int slot, int words)
{ generate_control(g,p,fp,slot,words,NULL,false); }

/* Use the last real short grant only as a prediction. The MAC's complete
 * active DCI, CORESET and beam configuration must match before reuse. */
typedef nfapi_nr_dl_tti_pdcch_pdu_rel15_t ctrl_pdu_t;
static pthread_mutex_t ctrl_lock = PTHREAD_MUTEX_INITIALIZER;
static ctrl_pdu_t learned_ctrl, prepared_ctrl;
static int learned_slot = -1, prepared_slots[2] = {-1,-1};
static PHY_VARS_gNB *learned_gnb, *prepared_gnb, *job_gnb;
static unsigned job_rnti;
static bool job_busy;
static c16_t prepared_grid[2][2*512] __attribute__((aligned(64)));
static int32_t prepared_wave[2][2*600] __attribute__((aligned(64)));
static _Thread_local struct { PHY_VARS_gNB *g; unsigned rnti; int slot, n, symbols; int32_t wave[1200]; } selected;

void render_control_wave(const NR_DL_FRAME_PARMS *fp,const c16_t *grid,int nsym,int32_t *wave)
{
    int off = 0;
    for (int s=0; s<nsym; ++s) {
      c16_t shifted[512] __attribute__((aligned(64))) = {0};
      fftshift_inverse(grid+s*512, shifted, 288, 512);
      const int cp = s ? fp->nb_prefix_samples : fp->nb_prefix_samples0;
      PHY_ofdm_mod((const int *)shifted,wave+off,512,1,cp,CYCLIC_PREFIX);
      off += 512+cp;
    }
}

static void prepare_control_job(void *unused)
{
  pthread_mutex_lock(&ctrl_lock);
  PHY_VARS_gNB *g = job_gnb;
  const NR_DL_FRAME_PARMS *fp = &g->frame_parms;
  prepared_ctrl = learned_ctrl;
  if (prepared_ctrl.dci_pdu[0].ScramblingRNTI == prepared_ctrl.dci_pdu[0].RNTI)
    prepared_ctrl.dci_pdu[0].ScramblingRNTI = job_rnti;
  prepared_ctrl.dci_pdu[0].RNTI = job_rnti;
  for (int i=0; i<2; ++i) {
    const int slot = (learned_slot + 10*i) % 20;
    c16_t *grid = prepared_grid[i];
    memset(grid, 0, sizeof(prepared_grid[i]));
    generate_control(g,&prepared_ctrl,&g->frame_parms,slot,1,grid,false);
    render_control_wave(fp,grid,prepared_ctrl.DurationSymbols,prepared_wave[i]);
    prepared_slots[i] = slot;
  }
  prepared_gnb = g;
  job_busy = false;
  pthread_mutex_unlock(&ctrl_lock);
}

void nr_msg4_prepare_control(PHY_VARS_gNB *g, unsigned rnti)
{
  if (pthread_mutex_trylock(&ctrl_lock)) return;
  bool launch = !job_busy && learned_gnb == g && learned_slot >= 0 &&
                !(prepared_gnb == g && prepared_ctrl.dci_pdu[0].RNTI == rnti);
  if (launch) { job_gnb = g; job_rnti = rnti; job_busy = true; }
  pthread_mutex_unlock(&ctrl_lock);
  if (launch) pushTpool(&g->threadPool,(task_t){.func=prepare_control_job,.args=NULL});
}

bool nr_msg4_use_control(PHY_VARS_gNB *g, const ctrl_pdu_t *p, int slot)
{
  selected.g = NULL;
  NR_DL_FRAME_PARMS *fp = &g->frame_parms;
  if (fp->N_RB_DL!=24 || fp->numerology_index!=1 || fp->ofdm_symbol_size!=512 || fp->Ncp ||
      fp->nb_antennas_tx!=1 || g->enable_analog_das || fp->nb_prefix_samples0>88 || fp->nb_prefix_samples>88 ||
      p->numDlDci!=1 || p->StartSymbolIndex || !p->DurationSymbols || p->DurationSymbols>2 ||
      pthread_mutex_trylock(&ctrl_lock)) return false;
  int i = slot == prepared_slots[0] ? 0 : slot == prepared_slots[1] ? 1 : -1;
  bool hit = i>=0 && prepared_gnb==g && !memcmp(p,&prepared_ctrl,offsetof(ctrl_pdu_t,dci_pdu)) &&
             !memcmp(p->dci_pdu,prepared_ctrl.dci_pdu,sizeof(p->dci_pdu[0])) &&
             !memcmp(&p->param_v4,&prepared_ctrl.param_v4,sizeof(p->param_v4));
  if (hit) {
    memcpy(g->common_vars.txdataF[0],prepared_grid[i],512*p->DurationSymbols*sizeof(c16_t));
    selected.symbols = p->DurationSymbols;
    selected.n = (512+fp->nb_prefix_samples0)+(p->DurationSymbols-1)*(512+fp->nb_prefix_samples);
    memcpy(selected.wave,prepared_wave[i],selected.n*sizeof(int32_t));
    selected.rnti=p->dci_pdu[0].RNTI; selected.slot=slot; selected.g=g;
  }
  memcpy(&learned_ctrl,p,offsetof(ctrl_pdu_t,dci_pdu));
  learned_ctrl.dci_pdu[0]=p->dci_pdu[0]; learned_ctrl.param_v4=p->param_v4;
  learned_slot = slot; learned_gnb = g;
  pthread_mutex_unlock(&ctrl_lock);
  if (hit) generate_control(g,p,fp,slot,1,NULL,true);
  return hit;
}

int32_t *nr_msg4_live_control_buffer(PHY_VARS_gNB *g,unsigned rnti,int slot,int nsym)
{
  const NR_DL_FRAME_PARMS *fp=&g->frame_parms;
  if (fp->nb_antennas_tx!=1 || fp->N_RB_DL!=24 || fp->numerology_index!=1 || fp->ofdm_symbol_size!=512 || fp->Ncp ||
      nsym<1 || nsym>2 || fp->nb_prefix_samples0>88 || fp->nb_prefix_samples>88) return NULL;
  selected.g=g; selected.rnti=rnti; selected.slot=slot; selected.symbols=nsym;
  selected.n=nsym*(512+fp->nb_prefix_samples)+fp->nb_prefix_samples0-fp->nb_prefix_samples;
  return selected.wave;
}
int nr_msg4_copy_control_wave(PHY_VARS_gNB *g, unsigned rnti, int slot, int32_t *out)
{
  if (selected.g != g || selected.rnti != rnti || selected.slot != slot) return 0;
  memcpy(out,selected.wave,selected.n*sizeof(*out));
  selected.g=NULL;
  return selected.symbols;
}
