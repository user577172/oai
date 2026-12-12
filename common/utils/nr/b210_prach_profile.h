#ifndef B210_PRACH_PROFILE_H
#define B210_PRACH_PROFILE_H

#include <stdlib.h>
#include <string.h>

/* The monolithic B210 test cell broadcasts the same CB pool it searches. */
static inline int b210_ra_preamble_count(void)
{
  const char *value = getenv("OAI_B210_EIGHT_PREAMBLES");
  return value && strcmp(value, "1") == 0 ? 8 : 64;
}

#endif
