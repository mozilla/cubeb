/*
 * Copyright © 2026 Mozilla Foundation
 *
 * This program is made available under an ISC-style license.  See the
 * accompanying file LICENSE for details.
 */
#ifndef CUBEB_RECLOCK_H
#define CUBEB_RECLOCK_H

#include <cstdint>

struct reclock_params {
  uint32_t rate;
  uint32_t target_ms;
  uint32_t max_ms;
  float silence_threshold_dbfs;
  int mode;
};

enum : int {
  reclock_mode_hard = 0,
  reclock_mode_silence_aware = 1,
};

#endif /* CUBEB_RECLOCK_H */
