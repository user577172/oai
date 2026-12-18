/* Strong-signal shortcut for the lab's single-block 80-bit Msg3. Rate recovery
 * already combined repeated LLRs. BG2 Z=16 punctures 32 systematic bits.
 * Solve those from received parity; test independent parity and the normal
 * transport CRC before using the result. Erasures/errors fall back to LDPC. */
#include "openair1/PHY/CODING/nrLDPC_encoder/Gen_shift_value.h"
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uint32_t missing; uint64_t known; uint64_t received[2]; } msg3_equation;
static msg3_equation msg3_check[672], msg3_inverse[32];
static bool msg3_inverse_ready;
static void xor_equation(msg3_equation *a, const msg3_equation *b)
{
  a->missing ^= b->missing;
  a->known ^= b->known;
  a->received[0] ^= b->received[0];
  a->received[1] ^= b->received[1];
}

__attribute__((constructor)) static void prepare_msg3_inverse(void)
{
  if (!getenv("OAI_B210_MSG4_DIRECT")) return;
  unsigned rank = 0;
  for (int i = 0; i < 672; ++i) {
    msg3_equation row = {0};
    for (int col = 0; col < 6; ++col) {
      const int base = (i / 16) * 10 + col;
      for (int j = 0; j < no_shift_values_BG2[base]; ++j) {
        const int shift = Gen_shift_values_BG2_Z_16[pointer_shift_values_BG2[base] + j];
        const int bit = 16 * col + ((shift + i + 1) % 16);
        if (bit < 32) row.missing ^= UINT32_C(1) << bit;
        else row.known ^= UINT64_C(1) << (bit-32);
      }
    }
    msg3_check[i] = row;
    if (i>=128) continue;
    row.received[i/64] = UINT64_C(1) << (i%64);
    for (int bit = 0; bit < 32; ++bit) {
      if (!(row.missing & (UINT32_C(1) << bit))) continue;
      if (!msg3_inverse[bit].missing) { msg3_inverse[bit] = row; ++rank; break; }
      xor_equation(&row, &msg3_inverse[bit]);
    }
  }
  if (rank != 32) return;
  for (int bit = 31; bit >= 0; --bit)
    for (int j = bit+1; j < 32; ++j)
      if (msg3_inverse[bit].missing & (UINT32_C(1) << j)) xor_equation(&msg3_inverse[bit], &msg3_inverse[j]);
  msg3_inverse_ready = true;
}

static bool decode_strong_msg3(const int16_t *llr, uint8_t out[12])
{
  if (!msg3_inverse_ready) return false;
  uint64_t known = 0, parity[2] = {0};
  for (int i = 0; i < 64; ++i) {
    if (!llr[i]) return false;
    known |= (uint64_t)(llr[i] < 0) << i;
  }
  for (int i = 0; i < 128; ++i) {
    if (!llr[128+i]) return false;
    parity[i/64] |= (uint64_t)(llr[128+i] < 0) << (i%64);
  }
  uint32_t missing = 0;
  for (int bit = 0; bit < 32; ++bit) {
    const msg3_equation *row = &msg3_inverse[bit];
    const uint64_t v = (row->known & known) ^ (row->received[0] & parity[0]) ^ (row->received[1] & parity[1]);
    missing |= (uint32_t)__builtin_parityll(v) << bit;
  }
  unsigned disagreements = 0;
  for (int i = 0; i < 128; ++i) {
    const unsigned expected = __builtin_parityll((msg3_check[i].known & known) ^ (uint64_t)(msg3_check[i].missing & missing));
    if (expected != ((parity[i/64] >> (i%64)) & 1) && ++disagreements > 2) return false;
  }
  memset(out, 0, 12);
  for (int i = 0; i < 96; ++i) {
    const unsigned bit = i < 32 ? (missing >> i) & 1 : (known >> (i-32)) & 1;
    out[i/8] |= bit << (7-i%8);
  }
  return true;
}

typedef struct { uint16_t index; unsigned magnitude; } msg3_observation;
/* Reliability-ordered information set decoding for the same short BG2 word.
 * Every equation comes from a received systematic or parity LLR. A full-rank
 * solve, a weighted codeword consistency check, and the usual TB CRC are required. */
static bool decode_reliable_msg3(const int16_t *llr, uint8_t out[12])
{
  if (!msg3_inverse_ready) return false;
  msg3_observation obs[64+672];
  struct { uint32_t first; uint64_t rest; unsigned rhs; } basis[96] = {0};
  unsigned peak=0;
  int count=0, rank=0;
  for (int i=0; i<64+672; ++i) {
    int sample=llr[i < 64 ? i : i+64];
    if (sample) {
      unsigned magnitude=(unsigned)abs(sample);
      if (magnitude>peak) peak=magnitude;
      obs[count++]=(msg3_observation){i,magnitude};
    }
  }
  if (count<192) return false;
  /* Count-sort confidence groups in O(E). The soft path needs at most
   * 96 independent rows, so never sort the remaining hundreds of LLRs. */
  uint16_t head[512], next[64+672];
  memset(head,0xff,sizeof(head));
  unsigned shift=0;
  while ((peak>>shift)>=512) ++shift;
  for (int j=count-1;j>=0;--j) {
    unsigned k=obs[j].magnitude>>shift;
    next[j]=head[k]; head[k]=(uint16_t)j;
  }
  for (int group=(int)(peak>>shift); group>=0 && rank<96; --group) {
    for (unsigned j=head[group]; j!=UINT16_MAX && rank<96; j=next[j]) {
    const int i=obs[j].index;
    uint32_t first=i<64 ? 0 : msg3_check[i-64].missing;
    uint64_t rest=i<64 ? UINT64_C(1)<<i : msg3_check[i-64].known;
    unsigned rhs=llr[i<64 ? i : i+64]<0;
    while (first || rest) {
      int bit=first ? __builtin_ctz(first) : 32+__builtin_ctzll(rest);
      if (!(basis[bit].first || basis[bit].rest)) {
        basis[bit].first=first; basis[bit].rest=rest; basis[bit].rhs=rhs; ++rank; break;
      }
      first ^= basis[bit].first; rest ^= basis[bit].rest; rhs ^= basis[bit].rhs;
    }
  }
  }
  if (rank!=96) return false;
  uint32_t first=0; uint64_t rest=0;
  for (int i=95;i>=0;--i) {
    unsigned b=basis[i].rhs ^ __builtin_parityll((basis[i].rest & rest) ^ (uint64_t)(basis[i].first & first));
    if (i<32) first|=(uint32_t)b<<i; else rest|=(uint64_t)b<<(i-32);
  }
  unsigned total=0, error=0;
  for (int j=0;j<count;++j) {
    const int i=obs[j].index;
    unsigned b=i<64 ? (rest>>i)&1 : __builtin_parityll((msg3_check[i-64].known & rest) ^ (uint64_t)(msg3_check[i-64].missing & first));
    total+=obs[j].magnitude;
    if (b!=(unsigned)(llr[i<64 ? i : i+64]<0)) error+=obs[j].magnitude;
  }
  if (8u*error>total) return false;
  memset(out,0,12);
  for (int i=0;i<96;++i) {
    unsigned b=i<32 ? (first>>i)&1 : (rest>>(i-32))&1;
    out[i/8]|=b<<(7-i%8);
  }
  return true;
}
