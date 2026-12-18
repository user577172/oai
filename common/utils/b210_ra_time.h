#ifndef OAI_B210_RA_TIME_H
#define OAI_B210_RA_TIME_H
#include <stdint.h>
#include <time.h>
#include <stdlib.h>
static inline int64_t b210_ra_clock(clockid_t which)
{
  struct timespec ts;
  clock_gettime(which, &ts);
  return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}
#endif
