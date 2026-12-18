/* SPDX-License-Identifier: LicenseRef-CSSL-1.0 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
// BG2 generator tables are already included by nr_msg3_strong.h.

/* TS 38.212 5.3.2 and 5.4.2.1. Single BG2 block with Zc=96, 888
 * payload bits + 16 CRC bits, then 56 filler bits. The first two
 * columns are punctured. For clean RV0 symbols, recover them from
 * the first four parity columns and require all redundant equations
 * to agree. The caller must also check the transport CRC. */
enum { B2_Z = 96, B2_K = 960, B2_USED = 904, B2_OMIT = 192, B2_ROWS = 384, B2_WORDS = 21 };
typedef struct {
  uint64_t mask[B2_WORDS];
} b2_row_t;
static b2_row_t b2_rows[B2_ROWS];
static bool b2_ready;

static inline bool b2_test(const b2_row_t *row, int pos)
{
  return (row->mask[pos / 64] >> (pos % 64)) & 1;
}

static inline void b2_toggle(b2_row_t *row, int pos)
{
  row->mask[pos / 64] ^= UINT64_C(1) << (pos % 64);
}

/* Factor once at load time, before any PHY threads start. All masks
 * are then read-only. The last 192 rows are consistency checks. */
__attribute__((constructor)) static void b2_prepare_data(void)
{
  const char *enabled = getenv("OAI_B210_BG2_FAST");
  if (!enabled || strcmp(enabled, "1") != 0)
    return;
  for (int r = 0; r < B2_ROWS; r++) {
    for (int col = 0; col < 10; col++) {
      const int base = (r / B2_Z) * 10 + col;
      for (int j = 0; j < no_shift_values_BG2[base]; j++) {
        int shift = Gen_shift_values_BG2_Z_96[pointer_shift_values_BG2[base] + j];
        b2_toggle(&b2_rows[r], B2_Z * col + (shift + r + 1) % B2_Z);
      }
    }
    b2_toggle(&b2_rows[r], B2_K + r);
  }
  for (int p = 0; p < B2_OMIT; p++) {
    int k = p;
    while (k < B2_ROWS && !b2_test(&b2_rows[k], p))
      k++;
    if (k == B2_ROWS)
      return;
    if (k != p) {
      b2_row_t tmp = b2_rows[p];
      b2_rows[p] = b2_rows[k];
      b2_rows[k] = tmp;
    }
    for (int r = 0; r < B2_ROWS; r++)
      if (r != p && b2_test(&b2_rows[r], p))
        for (int w = p / 64; w < B2_WORDS; w++)
          b2_rows[r].mask[w] ^= b2_rows[p].mask[w];
  }
  b2_ready = true;
}

static bool b2_decode_data(const int16_t *llr, uint8_t out[120])
{
  b2_row_t received = {0};
  for (int bit = B2_OMIT; bit < B2_K + B2_ROWS; bit++) {
    if (bit >= B2_USED && bit < B2_K)
      continue;
    const int v = llr[bit - B2_OMIT];
    if (v == 0)
      return false;
    if (v < 0)
      b2_toggle(&received, bit);
  }
  // Test the redundant rows first to make fallback inexpensive.
  for (int r = B2_ROWS - 1; r >= 0; r--) {
    uint64_t check = 0;
    for (int w = B2_OMIT / 64; w < B2_WORDS; w++)
      check ^= received.mask[w] & b2_rows[r].mask[w];
    if (__builtin_parityll(check)) {
      if (r >= B2_OMIT)
        return false;
      b2_toggle(&received, r);
    }
  }
  memset(out, 0, B2_K / 8);
  for (int bit = 0; bit < B2_USED; bit++)
    out[bit / 8] |= (unsigned)b2_test(&received, bit) << (7 - bit % 8);
  return true;
}
