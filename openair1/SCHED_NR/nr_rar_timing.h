#ifndef NR_RAR_TIMING_H
#define NR_RAR_TIMING_H
#include <stdbool.h>
#include <stdint.h>
#include <time.h>
typedef struct {
  bool active;
  int mode;
  int64_t queued, control_start, control_end, data_start, data_end, joined;
  int64_t encoder_start, encoder_end, ldpc_start, ldpc_end;
} nr_rar_timing_t;
extern _Thread_local nr_rar_timing_t nr_rar_timing;
static inline int64_t nr_rar_time_us(void)
{
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * INT64_C(1000000) + t.tv_nsec / 1000;
}
void nr_rar_prepare_encoder(void);
#endif
