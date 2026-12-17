/*
 * Copyright © 2026 Mozilla Foundation
 *
 * This program is made available under an ISC-style license.  See the
 * accompanying file LICENSE for details.
 */
#ifndef CUBEB_RECLOCK_H
#define CUBEB_RECLOCK_H

#include "cubeb_utils.h"
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <limits>
#include <type_traits>
#include <vector>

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

struct reclock_counters {
  long hard_inserts = 0;
  long hard_drops = 0;
  long hard_inserted_frames = 0;
  long hard_dropped_frames = 0;
  long soft_inserted_frames = 0;
  long soft_dropped_frames = 0;
  long startup_trimmed = 0;
  long startup_padded = 0;
};

/* Per-call facts the policy decides on, all in frames of the input rate. */
struct reclock_input {
  long chunk;
  long level;
  long need;
};

struct reclock_action {
  enum class kind {
    none,
    pre_prime_silence,
    startup_trim,
    startup_pad,
    startup_underrun,
    hard_underrun,
    hard_overflow,
    soft_drop,
    soft_insert,
  };

  reclock_action(kind k = kind::none, long n = 0, long f = 0)
      : type(k), frames(n), fade(f)
  {
  }

  kind type;
  /* Frames to drop, insert or append, depending on type. */
  long frames;
  /* Length of the crossfade or fade-out, where applicable. */
  long fade;
};

/* Answers how many leading frames of the buffer are quiet. */
class reclock_quiet_probe {
public:
  virtual long quiet_prefix(long frames) const = 0;
  virtual ~reclock_quiet_probe() {}
};

/* Maximum of values over roughly ten seconds, in buckets of one second. */
class reclock_sliding_max {
public:
  explicit reclock_sliding_max(long bucket_frames) : bucket_(bucket_frames) {}

  void add(long value) { current_ = std::max(current_, value); }

  void advance(long frames)
  {
    elapsed_ += frames;
    while (elapsed_ >= bucket_) {
      elapsed_ -= bucket_;
      buckets_[position_] = current_;
      position_ = (position_ + 1) % kBuckets;
      if (completed_ < kBuckets) {
        completed_++;
      }
      current_ = 0;
    }
  }

  long second_max() const
  {
    if (completed_ < 2) {
      return current_;
    }
    long first = 0;
    long second = 0;
    for (int i = 0; i < completed_; i++) {
      const long v = buckets_[i];
      if (v > first) {
        second = first;
        first = v;
      } else if (v > second) {
        second = v;
      }
    }
    return second;
  }

private:
  enum : int { kBuckets = 10 };
  const long bucket_;
  long elapsed_ = 0;
  long current_ = 0;
  long buckets_[kBuckets] = {};
  int position_ = 0;
  int completed_ = 0;
};

/* Decides how the input buffer must be corrected so that the duplex
 * resampler's input neither accumulates nor runs short. Pure logic: it never
 * touches samples, which it asks for through reclock_quiet_probe. */
class reclock_policy {
public:
  explicit reclock_policy(const reclock_params & params)
      : params_(params), input_max_(params.rate), output_max_(params.rate),
        window_min_(std::numeric_limits<long>::max())
  {
  }

  reclock_action decide(const reclock_input & in,
                        const reclock_quiet_probe & quiet)
  {
    input_max_.add(in.chunk);
    output_max_.add(in.need);
    input_max_.advance(in.need);
    output_max_.advance(in.need);

    const long need = in.need;
    const long headroom = in.level - need;

    if (!primed_) {
      if (in.chunk == 0) {
        counters_.startup_padded += need;
        return reclock_action(reclock_action::kind::pre_prime_silence, need);
      }
      primed_ = true;
      const long target = this->target();
      if (headroom > target) {
        counters_.startup_trimmed += headroom - target;
        return reclock_action(reclock_action::kind::startup_trim,
                              headroom - target);
      }
      if (headroom < target) {
        counters_.startup_padded += target - headroom;
        return reclock_action(reclock_action::kind::startup_pad,
                              target - headroom);
      }
      return reclock_action();
    }

    const long target = this->target();
    const long fade = this->fade();
    const bool window_ended = note_headroom(headroom, need);
    warmup_frames_ += need;
    const bool warming_up = warmup_frames_ <= 2 * rate();

    if (headroom < fade) {
      const long zeros = target + need - in.level;
      pending_ = 0;
      reset_window();
      if (warming_up) {
        counters_.startup_padded += zeros;
        return reclock_action(reclock_action::kind::startup_underrun, zeros,
                              fade);
      }
      counters_.hard_inserts++;
      counters_.hard_inserted_frames += zeros;
      return reclock_action(reclock_action::kind::hard_underrun, zeros, fade);
    }

    if (warming_up && headroom > target + band()) {
      counters_.startup_trimmed += headroom - target;
      return reclock_action(reclock_action::kind::startup_trim,
                            headroom - target);
    }

    if (window_ended) {
      const long window_min = window_min_;
      const long window_mean =
          window_frames_ > 0 ? static_cast<long>(window_sum_ / window_frames_)
                             : window_min_;
      reset_window();
      if (window_min > max_headroom()) {
        const long dropped = window_min - target;
        counters_.hard_drops++;
        counters_.hard_dropped_frames += dropped;
        pending_ = 0;
        return reclock_action(reclock_action::kind::hard_overflow, dropped,
                              fade);
      }
      if (params_.mode == reclock_mode_silence_aware) {
        if (window_mean > target + 2 * band()) {
          pending_ = window_mean - target;
        } else if (window_mean <= target - band()) {
          pending_ = -(target - window_mean);
        }
      }
    }

    if (pending_ > 0) {
      const long quiet_frames = quiet.quiet_prefix(in.level);
      if (quiet_frames > need) {
        const long dropped = std::min(pending_, quiet_frames - need);
        pending_ -= dropped;
        counters_.soft_dropped_frames += dropped;
        return reclock_action(reclock_action::kind::soft_drop, dropped);
      }
    } else if (pending_ < 0 && need >= 2 && quiet.quiet_prefix(need) == need) {
      const long inserted = std::min(-pending_, need / 2);
      pending_ += inserted;
      counters_.soft_inserted_frames += inserted;
      return reclock_action(reclock_action::kind::soft_insert, inserted);
    }

    return reclock_action();
  }

  long target() const
  {
    const long adaptive = chunk_in() + chunk_out() + frames_per_ms(1);
    const long base = frames_per_ms(params_.target_ms);
    return std::min(std::max(base, adaptive), rate() / 2);
  }

  long max_headroom() const
  {
    return std::max(frames_per_ms(params_.max_ms), target() + 2 * chunk_in());
  }

  long band() const { return std::max(chunk_in(), target() / 4); }

  long fade() const { return std::max(1L, std::min(64L, target() / 2)); }

  long pending() const { return pending_; }
  bool primed() const { return primed_; }
  const reclock_counters & counters() const { return counters_; }

private:
  long frames_per_ms(uint32_t ms) const
  {
    return static_cast<long>(static_cast<int64_t>(ms) * params_.rate / 1000);
  }

  long chunk_in() const
  {
    return std::min(input_max_.second_max(), rate() / 10);
  }

  long chunk_out() const
  {
    return std::min(output_max_.second_max(), rate() / 10);
  }

  bool note_headroom(long headroom, long need)
  {
    window_min_ = std::min(window_min_, headroom);
    window_sum_ += static_cast<long long>(headroom) * need;
    window_frames_ += need;
    return window_frames_ >= rate() / 2;
  }

  long rate() const { return static_cast<long>(params_.rate); }

  void reset_window()
  {
    window_min_ = std::numeric_limits<long>::max();
    window_sum_ = 0;
    window_frames_ = 0;
  }

  const reclock_params params_;
  reclock_sliding_max input_max_;
  reclock_sliding_max output_max_;
  long window_min_;
  long long window_sum_ = 0;
  long window_frames_ = 0;
  long warmup_frames_ = 0;
  long pending_ = 0;
  bool primed_ = false;
  reclock_counters counters_;
};

/* Read-only introspection of a reclocking buffer, for tests and diagnostics. */
class reclock_view {
public:
  virtual const reclock_counters & counters() const = 0;
  virtual const reclock_policy & policy() const = 0;
  virtual long frames() const = 0;
  virtual long frames_in() const = 0;
  virtual long frames_handed() const = 0;
  virtual ~reclock_view() {}
};

/* Holds the input cushion and applies the policy's actions to it. */
template <typename T>
class reclock_buffer : public reclock_quiet_probe, public reclock_view {
public:
  reclock_buffer(const reclock_params & params, uint32_t channels)
      : policy_(params), channels_(channels), rate_(params.rate),
        cushion_(
            static_cast<uint32_t>((params.rate + params.rate / 4) * channels)),
        scratch_(static_cast<uint32_t>(kMaxFade * channels)),
        dc_(channels, 0.0f),
        threshold_(std::pow(10.0f, params.silence_threshold_dbfs / 20.0f) *
                   (std::is_integral<T>::value ? 32768.0f : 1.0f))
  {
  }

  void push(const T * input, long frames)
  {
    if (frames > 0) {
      if (!policy_.primed()) {
        arm_fade_in(policy_.fade());
      }
      cushion_.push(input, frames * channels_);
      fade_in_new_frames(frames);
      frames_in_ += frames;
    }
    chunk_ = frames;
  }

  reclock_action decide(long need)
  {
    const reclock_input in = {chunk_, frames(), need};
    chunk_ = 0;
    return policy_.decide(in, *this);
  }

  void apply(const reclock_action & action)
  {
    using kind = reclock_action::kind;
    switch (action.type) {
    case kind::none:
      return;
    case kind::pre_prime_silence:
      cushion_.push_silence(action.frames * channels_);
      return;
    case kind::startup_underrun:
    case kind::hard_underrun:
      fade_out_tail(action.fade);
      cushion_.push_silence(action.frames * channels_);
      arm_fade_in(action.fade);
      return;
    case kind::startup_pad:
      cushion_.push_front_silence(action.frames * channels_);
      return;
    case kind::startup_trim:
    case kind::soft_drop:
      cushion_.pop(nullptr, action.frames * channels_);
      return;
    case kind::hard_overflow:
      crossfade_drop(action.frames, action.fade);
      return;
    case kind::soft_insert:
      repeat_front(action.frames);
      return;
    }
  }

  const T * data() const { return cushion_.data(); }

  long frames() const override
  {
    return static_cast<long>(cushion_.length() / channels_);
  }

  /* Removes the first `frames` frames, which the caller has handed on, and
   * tracks their DC level. */
  void consume(long frames)
  {
    assert(frames <= this->frames());
    frames_handed_ += frames;
    const T * s = cushion_.data();
    for (long i = 0; i < frames; i++) {
      for (uint32_t c = 0; c < channels_; c++) {
        const float x = static_cast<float>(s[i * channels_ + c]);
        dc_[c] += (x - dc_[c]) / static_cast<float>(rate_);
      }
    }
    cushion_.pop(nullptr, frames * channels_);
  }

  long quiet_prefix(long frames) const override
  {
    const long limit = std::min(frames, this->frames());
    const T * s = cushion_.data();
    for (long i = 0; i < limit; i++) {
      for (uint32_t c = 0; c < channels_; c++) {
        const float x = static_cast<float>(s[i * channels_ + c]);
        if (std::fabs(x - dc_[c]) >= threshold_) {
          return i;
        }
      }
    }
    return limit;
  }

  const reclock_policy & policy() const override { return policy_; }
  const reclock_counters & counters() const override
  {
    return policy_.counters();
  }
  long frames_in() const override { return frames_in_; }
  long frames_handed() const override { return frames_handed_; }

private:
  static const long kMaxFade = 64;

  static T from_float(float v)
  {
    if (std::is_integral<T>::value) {
      return static_cast<T>(std::lrint(v));
    }
    return static_cast<T>(v);
  }

  void fade_out_tail(long fade)
  {
    const long level = frames();
    const long f = std::min(fade, level);
    T * d = cushion_.data();
    for (long j = 0; j < f; j++) {
      const float gain = static_cast<float>(f - 1 - j) / static_cast<float>(f);
      const long index = (level - f + j) * channels_;
      for (uint32_t c = 0; c < channels_; c++) {
        d[index + c] = from_float(static_cast<float>(d[index + c]) * gain);
      }
    }
  }

  void crossfade_drop(long dropped, long fade)
  {
    const long f = std::min(fade, dropped);
    scratch_.clear();
    scratch_.push(cushion_.data() + (dropped - f) * channels_, f * channels_);
    cushion_.pop(nullptr, dropped * channels_);
    T * d = cushion_.data();
    const T * s = scratch_.data();
    for (long k = 0; k < f; k++) {
      const float gain = static_cast<float>(k + 1) / static_cast<float>(f + 1);
      for (uint32_t c = 0; c < channels_; c++) {
        const long index = k * channels_ + c;
        d[index] = from_float((1.0f - gain) * static_cast<float>(s[index]) +
                              gain * static_cast<float>(d[index]));
      }
    }
  }

  void arm_fade_in(long fade)
  {
    fade_in_total_ = fade;
    fade_in_left_ = fade;
  }

  void fade_in_new_frames(long frames)
  {
    const long count = std::min(fade_in_left_, frames);
    if (count <= 0) {
      return;
    }
    T * d = cushion_.data();
    const long start = this->frames() - frames;
    for (long k = 0; k < count; k++) {
      const long position = fade_in_total_ - fade_in_left_ + k;
      const float gain = static_cast<float>(position + 1) /
                         static_cast<float>(fade_in_total_ + 1);
      for (uint32_t c = 0; c < channels_; c++) {
        const long index = (start + k) * channels_ + c;
        d[index] = from_float(static_cast<float>(d[index]) * gain);
      }
    }
    fade_in_left_ -= count;
  }

  void repeat_front(long frames)
  {
    const long samples = frames * static_cast<long>(channels_);
    cushion_.push_front_silence(samples);
    T * d = cushion_.data();
    for (long i = 0; i < samples; i++) {
      d[i] = d[samples + i];
    }
  }

  reclock_policy policy_;
  const uint32_t channels_;
  const uint32_t rate_;
  auto_array<T> cushion_;
  auto_array<T> scratch_;
  std::vector<float> dc_;
  const float threshold_;
  long chunk_ = 0;
  long frames_in_ = 0;
  long frames_handed_ = 0;
  long fade_in_total_ = 0;
  long fade_in_left_ = 0;
};

#endif /* CUBEB_RECLOCK_H */
