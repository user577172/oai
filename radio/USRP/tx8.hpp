// SPDX-License-Identifier: LicenseRef-CSSL-1.0
#pragma once
#include <cstdint>
#include <cstring>
#include <vector>
#ifdef __riscv_vector
#include <riscv_vector.h>
#endif

// One timed CHDR word carries two complex samples as Q1,I1,Q0,I0 little endian.
// The B200 TX formatter appends 8 low zero bits to each lane. Match the previous
// OAI sc16 left shift by four at UHD peak=1, rounding ties to even and saturating.
inline int8_t b210_tx_q8(int16_t v)
{
  int q = v >> 4;
  const int r = v & 15;
  q += (r > 8) || (r == 8 && (q & 1));
  return q > 127 ? 127 : q < -128 ? -128 : q;
}

inline void b210_tx_pack8(const int16_t *src, int8_t *dst, size_t n)
{
#ifdef __riscv_vector
  const size_t cap = __riscv_vsetvlmax_e8m2();
  // One index vector suffices for all full and partial vector groups.
  const auto indices = __riscv_vxor_vx_u8m2(__riscv_vid_v_u8m2(cap), 3, cap);
  while (n >= 2) {
    const size_t vl = n / 2 < cap / 4 ? (n / 2) * 4 : cap;
    auto x = __riscv_vle16_v_i16m4(src, vl);
    auto q = __riscv_vnclip_wx_i8m2(x, 4, __RISCV_VXRM_RNE, vl);
    __riscv_vse8_v_i8m2(dst, __riscv_vrgather_vv_i8m2(q, indices, vl), vl);
    src += vl;
    dst += vl;
    n -= vl / 2;
  }
#else
  while (n >= 2) {
    for (int j = 3; j >= 0; --j)
      *dst++ = b210_tx_q8(src[j]);
    src += 4;
    n -= 2;
  }
#endif
  if (n) {
    dst[0] = dst[1] = 0;
    dst[2] = b210_tx_q8(src[1]);
    dst[3] = b210_tx_q8(src[0]);
  }
}

// UHD's legacy B2xx send_packet_handler invokes converters on the submitter's
// stack once per fragment. Cache only the immutable, pre-rendered BCCH frames.
struct B210TxCache {
  const void *base = nullptr;
  size_t count = 0;
  std::vector<int8_t> packed;
  void build(const int32_t *src, size_t n)
  {
    base = src;
    count = n;
    packed.resize((n + 1) / 2 * 4);
    b210_tx_pack8(reinterpret_cast<const int16_t *>(src), packed.data(), n);
  }
  bool copy(const void *src, void *dst, size_t n) const
  {
    const uintptr_t bytes = reinterpret_cast<uintptr_t>(src) - reinterpret_cast<uintptr_t>(base);
    const size_t offset = bytes / 4;
    if (!base || bytes % 8 || offset >= count || n > count - offset || ((n & 1) && n != count - offset))
      return false;
    std::memcpy(dst, packed.data() + offset * 2, (n + 1) / 2 * 4);
    return true;
  }
};
inline thread_local const B210TxCache *b210_active_cache = nullptr;
struct B210TxScope {
  explicit B210TxScope(const B210TxCache &c) { b210_active_cache = c.base ? &c : nullptr; }
  ~B210TxScope() { b210_active_cache = nullptr; }
};
