/*
 * Copyright © 2016 Mozilla Foundation
 *
 * This program is made available under an ISC-style license.  See the
 * accompanying file LICENSE for details.
 */
#ifndef NOMINMAX
#define NOMINMAX
#endif // NOMINMAX
#include "cubeb/cubeb.h"
#include "cubeb_audio_dump.h"
#include "cubeb_log.h"
#include "cubeb_resampler.h"
// #define ENABLE_NORMAL_LOG
// #define ENABLE_VERBOSE_LOG
#include "common.h"
#include "cubeb_reclock.h"
#include "cubeb_resampler_internal.h"
#include "gtest/gtest.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <queue>
#include <random>
#include <stdio.h>
#include <thread>

/* Windows cmath USE_MATH_DEFINE thing... */
const float PI = 3.14159265359f;

/* Testing all sample rates is very long, so if THOROUGH_TESTING is not defined,
 * only part of the test suite is ran. */
#ifdef THOROUGH_TESTING
/* Some standard sample rates we're testing with. */
const uint32_t sample_rates[] = {8000,  16000, 32000, 44100,
                                 48000, 88200, 96000, 192000};
/* The maximum number of channels we're resampling. */
const uint32_t max_channels = 2;
/* The minimum an maximum number of milliseconds we're resampling for. This is
 * used to simulate the fact that the audio stream is resampled in chunks,
 * because audio is delivered using callbacks. */
const uint32_t min_chunks = 10; /* ms */
const uint32_t max_chunks = 30; /* ms */
const uint32_t chunk_increment = 1;

#else

const uint32_t sample_rates[] = {
    8000,
    44100,
    48000,
};
const uint32_t max_channels = 2;
const uint32_t min_chunks = 10; /* ms */
const uint32_t max_chunks = 30; /* ms */
const uint32_t chunk_increment = 10;
#endif

// #define DUMP_ARRAYS
#ifdef DUMP_ARRAYS
/**
 * Files produced by dump(...) can be converted to .wave files using:
 *
 * sox -c <channel_count> -r <rate> -e float -b 32  file.raw file.wav
 *
 * for floating-point audio, or:
 *
 * sox -c <channel_count> -r <rate> -e unsigned -b 16  file.raw file.wav
 *
 * for 16bit integer audio.
 */

/* Use the correct implementation of fopen, depending on the platform. */
void
fopen_portable(FILE ** f, const char * name, const char * mode)
{
#ifdef WIN32
  fopen_s(f, name, mode);
#else
  *f = fopen(name, mode);
#endif
}

template <typename T>
void
dump(const char * name, T * frames, size_t count)
{
  FILE * file;
  fopen_portable(&file, name, "wb");

  if (!file) {
    fprintf(stderr, "error opening %s\n", name);
    return;
  }

  if (count != fwrite(frames, sizeof(T), count, file)) {
    fprintf(stderr, "error writing to %s\n", name);
  }
  fclose(file);
}
#else
template <typename T>
void
dump(const char * name, T * frames, size_t count)
{
}
#endif

// The more the ratio is far from 1, the more we accept a big error.
float
epsilon_tweak_ratio(float ratio)
{
  return ratio >= 1 ? ratio : 1 / ratio;
}

// Epsilon values for comparing resampled data to expected data.
// The bigger the resampling ratio is, the more lax we are about errors.
template <typename T>
T
epsilon(float ratio);

template <>
float
epsilon(float ratio)
{
  return 0.08f * epsilon_tweak_ratio(ratio);
}

template <>
int16_t
epsilon(float ratio)
{
  return static_cast<int16_t>(10 * epsilon_tweak_ratio(ratio));
}

/**
 * This takes sine waves with a certain `channels` count, `source_rate`, and
 * resample them, by chunk of `chunk_duration` milliseconds, to `target_rate`.
 * Then a sample-wise comparison is performed against a sine wave generated at
 * the correct rate.
 */
template <typename T>
void
test_resampler_one_way(uint32_t channels, uint32_t source_rate,
                       uint32_t target_rate, float chunk_duration)
{
  size_t chunk_duration_in_source_frames =
      static_cast<uint32_t>(ceil(chunk_duration * source_rate / 1000.));
  float resampling_ratio = static_cast<float>(source_rate) / target_rate;
  cubeb_resampler_speex_one_way<T> resampler(channels, source_rate, target_rate,
                                             3);
  auto_array<T> source(channels * source_rate * 10);
  auto_array<T> destination(channels * target_rate * 10);
  auto_array<T> expected(channels * target_rate * 10);
  uint32_t phase_index = 0;
  uint32_t offset = 0;
  const uint32_t buf_len = 2; /* seconds */

  // generate a sine wave in each channel, at the source sample rate
  source.push_silence(channels * source_rate * buf_len);
  while (offset != source.length()) {
    float p = phase_index++ / static_cast<float>(source_rate);
    for (uint32_t j = 0; j < channels; j++) {
      source.data()[offset++] = 0.5 * sin(440. * 2 * PI * p);
    }
  }

  dump("input.raw", source.data(), source.length());

  expected.push_silence(channels * target_rate * buf_len);
  // generate a sine wave in each channel, at the target sample rate.
  // Insert silent samples at the beginning to account for the resampler
  // latency.
  offset = resampler.latency() * channels;
  for (uint32_t i = 0; i < offset; i++) {
    expected.data()[i] = 0.0f;
  }
  phase_index = 0;
  while (offset != expected.length()) {
    float p = phase_index++ / static_cast<float>(target_rate);
    for (uint32_t j = 0; j < channels; j++) {
      expected.data()[offset++] = 0.5 * sin(440. * 2 * PI * p);
    }
  }

  dump("expected.raw", expected.data(), expected.length());

  // resample by chunk
  uint32_t write_offset = 0;
  destination.push_silence(channels * target_rate * buf_len);
  while (write_offset < destination.length()) {
    size_t output_frames = static_cast<uint32_t>(
        floor(chunk_duration_in_source_frames / resampling_ratio));
    uint32_t input_frames = resampler.input_needed_for_output(output_frames);
    resampler.input(source.data(), input_frames);
    source.pop(nullptr, input_frames * channels);
    resampler.output(
        destination.data() + write_offset,
        std::min(output_frames,
                 (destination.length() - write_offset) / channels));
    write_offset += output_frames * channels;
  }

  dump("output.raw", destination.data(), expected.length());

  // compare, taking the latency into account
  bool fuzzy_equal = true;
  for (uint32_t i = resampler.latency() + 1; i < expected.length(); i++) {
    float diff = fabs(expected.data()[i] - destination.data()[i]);
    if (diff > epsilon<T>(resampling_ratio)) {
      fprintf(stderr, "divergence at %d: %f %f (delta %f)\n", i,
              expected.data()[i], destination.data()[i], diff);
      fuzzy_equal = false;
    }
  }
  ASSERT_TRUE(fuzzy_equal);
}

template <typename T>
cubeb_sample_format
cubeb_format();

template <>
cubeb_sample_format
cubeb_format<float>()
{
  return CUBEB_SAMPLE_FLOAT32NE;
}

template <>
cubeb_sample_format
cubeb_format<short>()
{
  return CUBEB_SAMPLE_S16NE;
}

struct osc_state {
  osc_state()
      : input_phase_index(0), output_phase_index(0), output_offset(0),
        input_channels(0), output_channels(0)
  {
  }
  uint32_t input_phase_index;
  uint32_t max_output_phase_index;
  uint32_t output_phase_index;
  uint32_t output_offset;
  uint32_t input_channels;
  uint32_t output_channels;
  uint32_t output_rate;
  uint32_t target_rate;
  auto_array<float> input;
  auto_array<float> output;
};

uint32_t
fill_with_sine(float * buf, uint32_t rate, uint32_t channels, uint32_t frames,
               uint32_t initial_phase)
{
  uint32_t offset = 0;
  for (uint32_t i = 0; i < frames; i++) {
    float p = initial_phase++ / static_cast<float>(rate);
    for (uint32_t j = 0; j < channels; j++) {
      buf[offset++] = 0.5 * sin(440. * 2 * PI * p);
    }
  }
  return initial_phase;
}

long
data_cb_resampler(cubeb_stream * /*stm*/, void * user_ptr,
                  const void * input_buffer, void * output_buffer,
                  long frame_count)
{
  osc_state * state = reinterpret_cast<osc_state *>(user_ptr);
  const float * in = reinterpret_cast<const float *>(input_buffer);
  float * out = reinterpret_cast<float *>(output_buffer);

  state->input.push(in, frame_count * state->input_channels);

  /* Check how much output frames we need to write */
  uint32_t remaining =
      state->max_output_phase_index - state->output_phase_index;
  uint32_t to_write = std::min<uint32_t>(remaining, frame_count);
  state->output_phase_index =
      fill_with_sine(out, state->target_rate, state->output_channels, to_write,
                     state->output_phase_index);

  return to_write;
}

template <typename T>
bool
array_fuzzy_equal(const auto_array<T> & lhs, const auto_array<T> & rhs, T epsi)
{
  uint32_t len = std::min(lhs.length(), rhs.length());

  for (uint32_t i = 0; i < len; i++) {
    if (fabs(lhs.at(i) - rhs.at(i)) > epsi) {
      std::cout << "not fuzzy equal at index: " << i << " lhs: " << lhs.at(i)
                << " rhs: " << rhs.at(i)
                << " delta: " << fabs(lhs.at(i) - rhs.at(i))
                << " epsilon: " << epsi << std::endl;
      return false;
    }
  }
  return true;
}

template <typename T>
void
test_resampler_duplex(uint32_t input_channels, uint32_t output_channels,
                      uint32_t input_rate, uint32_t output_rate,
                      uint32_t target_rate, float chunk_duration)
{
  cubeb_stream_params input_params;
  cubeb_stream_params output_params;
  osc_state state;

  input_params.format = output_params.format = cubeb_format<T>();
  state.input_channels = input_params.channels = input_channels;
  state.output_channels = output_params.channels = output_channels;
  input_params.rate = input_rate;
  state.output_rate = output_params.rate = output_rate;
  state.target_rate = target_rate;
  input_params.prefs = output_params.prefs = CUBEB_STREAM_PREF_NONE;
  long got;

  cubeb_resampler * resampler = cubeb_resampler_create(
      (cubeb_stream *)nullptr, &input_params, &output_params, target_rate,
      data_cb_resampler, (void *)&state, CUBEB_RESAMPLER_QUALITY_VOIP,
      CUBEB_RESAMPLER_RECLOCK_NONE);

  long out_latency = cubeb_resampler_latency(resampler);
  long in_latency = cubeb_resampler_input_latency(resampler);

  const uint32_t duration_s = 2;
  int32_t duration_frames = duration_s * target_rate;
  uint32_t output_array_frame_count = chunk_duration * output_rate / 1000;
  auto_array<float> input_buffer;
  auto_array<float> output_buffer(output_channels * output_array_frame_count);
  auto_array<float> expected_resampled_input(input_channels * duration_frames);
  auto_array<float> expected_resampled_output(output_channels * output_rate *
                                              duration_s);

  state.max_output_phase_index = duration_s * target_rate;

  expected_resampled_input.push_silence(input_channels * duration_frames);
  expected_resampled_output.push_silence(output_channels * output_rate *
                                         duration_s);

  fill_with_sine(expected_resampled_input.data() + in_latency * input_channels,
                 target_rate, input_channels, duration_frames - in_latency, 0);
  fill_with_sine(
      expected_resampled_output.data() + out_latency * output_channels,
      output_rate, output_channels, output_rate * duration_s - out_latency, 0);

  while (state.output_phase_index != state.max_output_phase_index) {
    long frames_to_provide = cubeb_resampler_input_needed_for_output(
        resampler, output_array_frame_count);
    assert(frames_to_provide >= 0);

    input_buffer.reserve(input_channels * (uint32_t)frames_to_provide);
    state.input_phase_index =
        fill_with_sine(input_buffer.data(), input_rate, input_channels,
                       (uint32_t)frames_to_provide, state.input_phase_index);
    long input_consumed = frames_to_provide;
    input_buffer.set_length(input_channels * (uint32_t)frames_to_provide);

    got = cubeb_resampler_fill(resampler, input_buffer.data(), &input_consumed,
                               output_buffer.data(), output_array_frame_count);
    ASSERT_EQ(input_consumed, frames_to_provide);

    input_buffer.clear();

    state.output.push(output_buffer.data(), got * state.output_channels);
  }

  dump("input_expected.raw", expected_resampled_input.data(),
       expected_resampled_input.length());
  dump("output_expected.raw", expected_resampled_output.data(),
       expected_resampled_output.length());
  dump("input.raw", state.input.data(), state.input.length());
  dump("output.raw", state.output.data(), state.output.length());

  ASSERT_TRUE(array_fuzzy_equal(
      state.input, expected_resampled_input,
      epsilon<T>(static_cast<float>(input_rate) / target_rate)));
  ASSERT_TRUE(array_fuzzy_equal(
      state.output, expected_resampled_output,
      epsilon<T>(static_cast<float>(output_rate) / target_rate)));

  cubeb_resampler_destroy(resampler);
}

#define array_size(x) (sizeof(x) / sizeof(x[0]))

TEST(cubeb, resampler_one_way)
{
  /* Test one way resamplers */
  for (uint32_t channels = 1; channels <= max_channels; channels++) {
    for (uint32_t source_rate = 0; source_rate < array_size(sample_rates);
         source_rate++) {
      for (uint32_t dest_rate = 0; dest_rate < array_size(sample_rates);
           dest_rate++) {
        for (uint32_t chunk_duration = min_chunks; chunk_duration < max_chunks;
             chunk_duration += chunk_increment) {
          fprintf(stderr,
                  "one_way: channels: %d, source_rate: %d, dest_rate: %d, "
                  "chunk_duration: %d\n",
                  channels, sample_rates[source_rate], sample_rates[dest_rate],
                  chunk_duration);
          test_resampler_one_way<float>(channels, sample_rates[source_rate],
                                        sample_rates[dest_rate],
                                        chunk_duration);
        }
      }
    }
  }
}

TEST(cubeb, resampler_duplex)
{
  for (uint32_t input_channels = 1; input_channels <= max_channels;
       input_channels++) {
    for (uint32_t output_channels = 1; output_channels <= max_channels;
         output_channels++) {
      for (uint32_t source_rate_input = 0;
           source_rate_input < array_size(sample_rates); source_rate_input++) {
        for (uint32_t source_rate_output = 0;
             source_rate_output < array_size(sample_rates);
             source_rate_output++) {
          for (uint32_t dest_rate = 0; dest_rate < array_size(sample_rates);
               dest_rate++) {
            for (uint32_t chunk_duration = min_chunks;
                 chunk_duration < max_chunks;
                 chunk_duration += chunk_increment) {
              fprintf(stderr,
                      "input channels:%d output_channels:%d input_rate:%d "
                      "output_rate:%d target_rate:%d chunk_ms:%d\n",
                      input_channels, output_channels,
                      sample_rates[source_rate_input],
                      sample_rates[source_rate_output], sample_rates[dest_rate],
                      chunk_duration);
              test_resampler_duplex<float>(input_channels, output_channels,
                                           sample_rates[source_rate_input],
                                           sample_rates[source_rate_output],
                                           sample_rates[dest_rate],
                                           chunk_duration);
            }
          }
        }
      }
    }
  }
}

long
test_output_only_noop_data_cb(cubeb_stream * /*stm*/, void * /*user_ptr*/,
                              const void * input_buffer, void * output_buffer,
                              long frame_count)
{
  EXPECT_TRUE(output_buffer);
  EXPECT_TRUE(!input_buffer);
  return frame_count;
}

TEST(cubeb, resampler_output_only_noop)
{
  cubeb_stream_params output_params;
  int target_rate;

  output_params.rate = 44100;
  output_params.channels = 1;
  output_params.format = CUBEB_SAMPLE_FLOAT32NE;
  target_rate = output_params.rate;

  cubeb_resampler * resampler = cubeb_resampler_create(
      (cubeb_stream *)nullptr, nullptr, &output_params, target_rate,
      test_output_only_noop_data_cb, nullptr, CUBEB_RESAMPLER_QUALITY_VOIP,
      CUBEB_RESAMPLER_RECLOCK_NONE);
  const long out_frames = 128;
  float out_buffer[out_frames];
  long got;

  got =
      cubeb_resampler_fill(resampler, nullptr, nullptr, out_buffer, out_frames);

  ASSERT_EQ(got, out_frames);

  cubeb_resampler_destroy(resampler);
}

long
test_drain_data_cb(cubeb_stream * /*stm*/, void * user_ptr,
                   const void * input_buffer, void * output_buffer,
                   long frame_count)
{
  EXPECT_TRUE(output_buffer);
  EXPECT_TRUE(!input_buffer);
  auto cb_count = static_cast<int *>(user_ptr);
  (*cb_count)++;
  return frame_count - 1;
}

TEST(cubeb, resampler_drain)
{
  cubeb_stream_params output_params;
  int target_rate;

  output_params.rate = 44100;
  output_params.channels = 1;
  output_params.format = CUBEB_SAMPLE_FLOAT32NE;
  target_rate = 48000;
  int cb_count = 0;

  cubeb_resampler * resampler = cubeb_resampler_create(
      (cubeb_stream *)nullptr, nullptr, &output_params, target_rate,
      test_drain_data_cb, &cb_count, CUBEB_RESAMPLER_QUALITY_VOIP,
      CUBEB_RESAMPLER_RECLOCK_NONE);

  const long out_frames = 128;
  float out_buffer[out_frames];
  long got;

  do {
    got = cubeb_resampler_fill(resampler, nullptr, nullptr, out_buffer,
                               out_frames);
  } while (got == out_frames);

  /* The callback should be called once but not again after returning <
   * frame_count. */
  ASSERT_EQ(cb_count, 1);

  cubeb_resampler_destroy(resampler);
}

// gtest does not support using ASSERT_EQ and friend in a function that returns
// a value.
void
check_output(const void * input_buffer, void * output_buffer, long frame_count)
{
  ASSERT_EQ(input_buffer, nullptr);
  ASSERT_EQ(frame_count, 256);
  ASSERT_TRUE(!!output_buffer);
}

long
cb_passthrough_resampler_output(cubeb_stream * /*stm*/, void * /*user_ptr*/,
                                const void * input_buffer, void * output_buffer,
                                long frame_count)
{
  check_output(input_buffer, output_buffer, frame_count);
  return frame_count;
}

TEST(cubeb, resampler_passthrough_output_only)
{
  // Test that the passthrough resampler works when there is only an output
  // stream.
  cubeb_stream_params output_params;

  const size_t output_channels = 2;
  output_params.channels = output_channels;
  output_params.rate = 44100;
  output_params.format = CUBEB_SAMPLE_FLOAT32NE;
  int target_rate = output_params.rate;

  cubeb_resampler * resampler = cubeb_resampler_create(
      (cubeb_stream *)nullptr, nullptr, &output_params, target_rate,
      cb_passthrough_resampler_output, nullptr, CUBEB_RESAMPLER_QUALITY_VOIP,
      CUBEB_RESAMPLER_RECLOCK_NONE);

  float output_buffer[output_channels * 256];

  long got;
  for (uint32_t i = 0; i < 30; i++) {
    got = cubeb_resampler_fill(resampler, nullptr, nullptr, output_buffer, 256);
    ASSERT_EQ(got, 256);
  }

  cubeb_resampler_destroy(resampler);
}

// gtest does not support using ASSERT_EQ and friend in a function that returns
// a value.
void
check_input(const void * input_buffer, void * output_buffer, long frame_count)
{
  ASSERT_EQ(output_buffer, nullptr);
  ASSERT_EQ(frame_count, 256);
  ASSERT_TRUE(!!input_buffer);
}

long
cb_passthrough_resampler_input(cubeb_stream * /*stm*/, void * /*user_ptr*/,
                               const void * input_buffer, void * output_buffer,
                               long frame_count)
{
  check_input(input_buffer, output_buffer, frame_count);
  return frame_count;
}

TEST(cubeb, resampler_passthrough_input_only)
{
  // Test that the passthrough resampler works when there is only an output
  // stream.
  cubeb_stream_params input_params;

  const size_t input_channels = 2;
  input_params.channels = input_channels;
  input_params.rate = 44100;
  input_params.format = CUBEB_SAMPLE_FLOAT32NE;
  int target_rate = input_params.rate;

  cubeb_resampler * resampler = cubeb_resampler_create(
      (cubeb_stream *)nullptr, &input_params, nullptr, target_rate,
      cb_passthrough_resampler_input, nullptr, CUBEB_RESAMPLER_QUALITY_VOIP,
      CUBEB_RESAMPLER_RECLOCK_NONE);

  float input_buffer[input_channels * 256];

  long got;
  for (uint32_t i = 0; i < 30; i++) {
    long int frames = 256;
    got = cubeb_resampler_fill(resampler, input_buffer, &frames, nullptr, 0);
    ASSERT_EQ(got, 256);
  }

  cubeb_resampler_destroy(resampler);
}

template <typename T>
long
seq(T * array, int stride, long start, long count)
{
  uint32_t output_idx = 0;
  for (int i = 0; i < count; i++) {
    for (int j = 0; j < stride; j++) {
      array[output_idx + j] = static_cast<T>(start + i);
    }
    output_idx += stride;
  }
  return start + count;
}

template <typename T>
void
is_seq(T * array, int stride, long count, long expected_start)
{
  uint32_t output_index = 0;
  for (long i = 0; i < count; i++) {
    for (int j = 0; j < stride; j++) {
      ASSERT_EQ(array[output_index + j], expected_start + i);
    }
    output_index += stride;
  }
}

template <typename T>
void
is_not_seq(T * array, int stride, long count, long expected_start)
{
  uint32_t output_index = 0;
  for (long i = 0; i < count; i++) {
    for (int j = 0; j < stride; j++) {
      ASSERT_NE(array[output_index + j], expected_start + i);
    }
    output_index += stride;
  }
}

struct closure {
  int input_channel_count;
};

// gtest does not support using ASSERT_EQ and friend in a function that returns
// a value.
template <typename T>
void
check_duplex(const T * input_buffer, T * output_buffer, long frame_count,
             int input_channel_count)
{
  ASSERT_EQ(frame_count, 256);
  // Silence scan-build warning.
  ASSERT_TRUE(!!output_buffer);
  assert(output_buffer);
  ASSERT_TRUE(!!input_buffer);
  assert(input_buffer);

  int output_index = 0;
  int input_index = 0;
  for (int i = 0; i < frame_count; i++) {
    // output is two channels, input one or two channels.
    if (input_channel_count == 1) {
      output_buffer[output_index] = output_buffer[output_index + 1] =
          input_buffer[i];
    } else if (input_channel_count == 2) {
      output_buffer[output_index] = input_buffer[input_index];
      output_buffer[output_index + 1] = input_buffer[input_index + 1];
    }
    output_index += 2;
    input_index += input_channel_count;
  }
}

long
cb_passthrough_resampler_duplex(cubeb_stream * /*stm*/, void * user_ptr,
                                const void * input_buffer, void * output_buffer,
                                long frame_count)
{
  closure * c = reinterpret_cast<closure *>(user_ptr);
  check_duplex<float>(static_cast<const float *>(input_buffer),
                      static_cast<float *>(output_buffer), frame_count,
                      c->input_channel_count);
  return frame_count;
}

TEST(cubeb, resampler_passthrough_duplex_callback_reordering)
{
  // Test that when pre-buffering on resampler creation, we can survive an input
  // callback being delayed.

  cubeb_stream_params input_params;
  cubeb_stream_params output_params;

  const int input_channels = 1;
  const int output_channels = 2;

  input_params.channels = input_channels;
  input_params.rate = 44100;
  input_params.format = CUBEB_SAMPLE_FLOAT32NE;

  output_params.channels = output_channels;
  output_params.rate = input_params.rate;
  output_params.format = CUBEB_SAMPLE_FLOAT32NE;

  int target_rate = input_params.rate;

  closure c;
  c.input_channel_count = input_channels;

  cubeb_resampler * resampler = cubeb_resampler_create(
      (cubeb_stream *)nullptr, &input_params, &output_params, target_rate,
      cb_passthrough_resampler_duplex, &c, CUBEB_RESAMPLER_QUALITY_VOIP,
      CUBEB_RESAMPLER_RECLOCK_NONE);

  const long BUF_BASE_SIZE = 256;
  float input_buffer_prebuffer[input_channels * BUF_BASE_SIZE * 2];
  float input_buffer_glitch[input_channels * BUF_BASE_SIZE * 2];
  float input_buffer_normal[input_channels * BUF_BASE_SIZE];
  float output_buffer[output_channels * BUF_BASE_SIZE];

  long seq_idx = 0;
  long output_seq_idx = 0;

  long prebuffer_frames =
      ARRAY_LENGTH(input_buffer_prebuffer) / input_params.channels;
  seq_idx =
      seq(input_buffer_prebuffer, input_channels, seq_idx, prebuffer_frames);

  long got =
      cubeb_resampler_fill(resampler, input_buffer_prebuffer, &prebuffer_frames,
                           output_buffer, BUF_BASE_SIZE);

  output_seq_idx += BUF_BASE_SIZE;

  // prebuffer_frames holds all provided frames, even if some are in the
  // internal buffer.
  ASSERT_EQ(prebuffer_frames, BUF_BASE_SIZE * 2);
  ASSERT_EQ(got, BUF_BASE_SIZE);

  for (uint32_t i = 0; i < 300; i++) {
    long int frames = BUF_BASE_SIZE;
    // Simulate that sometimes, we don't have the input callback on time
    if (i != 0 && (i % 100) == 0) {
      long zero = 0;
      got =
          cubeb_resampler_fill(resampler, input_buffer_normal /* unused here */,
                               &zero, output_buffer, BUF_BASE_SIZE);
      is_seq(output_buffer, 2, BUF_BASE_SIZE, output_seq_idx);
      output_seq_idx += BUF_BASE_SIZE;
    } else if (i != 0 && (i % 100) == 1) {
      // if this is the case, the on the next iteration, we'll have twice the
      // amount of input frames
      seq_idx =
          seq(input_buffer_glitch, input_channels, seq_idx, BUF_BASE_SIZE * 2);
      frames = 2 * BUF_BASE_SIZE;
      got = cubeb_resampler_fill(resampler, input_buffer_glitch, &frames,
                                 output_buffer, BUF_BASE_SIZE);
      is_seq(output_buffer, 2, BUF_BASE_SIZE, output_seq_idx);
      output_seq_idx += BUF_BASE_SIZE;
    } else {
      // normal case
      seq_idx =
          seq(input_buffer_normal, input_channels, seq_idx, BUF_BASE_SIZE);
      long normal_input_frame_count = 256;
      got = cubeb_resampler_fill(resampler, input_buffer_normal,
                                 &normal_input_frame_count, output_buffer,
                                 BUF_BASE_SIZE);
      is_seq(output_buffer, 2, BUF_BASE_SIZE, output_seq_idx);
      output_seq_idx += BUF_BASE_SIZE;
    }
    ASSERT_EQ(got, BUF_BASE_SIZE);
  }

  cubeb_resampler_destroy(resampler);
}

// Artificially simulate output thread underruns,
// by building up artificial delay in the input.
// Check that the frame drop logic kicks in.
TEST(cubeb, resampler_drift_drop_data)
{
  for (uint32_t input_channels = 1; input_channels < 3; input_channels++) {
    cubeb_stream_params input_params;
    cubeb_stream_params output_params;

    const int output_channels = 2;
    const int sample_rate = 44100;

    input_params.channels = input_channels;
    input_params.rate = sample_rate;
    input_params.format = CUBEB_SAMPLE_FLOAT32NE;

    output_params.channels = output_channels;
    output_params.rate = sample_rate;
    output_params.format = CUBEB_SAMPLE_FLOAT32NE;

    int target_rate = input_params.rate;

    closure c;
    c.input_channel_count = input_channels;

    cubeb_resampler * resampler = cubeb_resampler_create(
        (cubeb_stream *)nullptr, &input_params, &output_params, target_rate,
        cb_passthrough_resampler_duplex, &c, CUBEB_RESAMPLER_QUALITY_VOIP,
        CUBEB_RESAMPLER_RECLOCK_NONE);

    const long BUF_BASE_SIZE = 256;

    // The factor by which the deadline is missed. This is intentionally
    // kind of large to trigger the frame drop quickly. In real life, multiple
    // smaller under-runs would accumulate.
    const long UNDERRUN_FACTOR = 10;
    // Number buffer used for pre-buffering, that some backends do.
    const long PREBUFFER_FACTOR = 2;

    std::vector<float> input_buffer_prebuffer(input_channels * BUF_BASE_SIZE *
                                              PREBUFFER_FACTOR);
    std::vector<float> input_buffer_glitch(input_channels * BUF_BASE_SIZE *
                                           UNDERRUN_FACTOR);
    std::vector<float> input_buffer_normal(input_channels * BUF_BASE_SIZE);
    std::vector<float> output_buffer(output_channels * BUF_BASE_SIZE);

    long seq_idx = 0;
    long output_seq_idx = 0;

    long prebuffer_frames =
        input_buffer_prebuffer.size() / input_params.channels;
    seq_idx = seq(input_buffer_prebuffer.data(), input_channels, seq_idx,
                  prebuffer_frames);

    long got = cubeb_resampler_fill(resampler, input_buffer_prebuffer.data(),
                                    &prebuffer_frames, output_buffer.data(),
                                    BUF_BASE_SIZE);

    output_seq_idx += BUF_BASE_SIZE;

    // prebuffer_frames holds all provided frames, even if some are in the
    // internal buffer.
    ASSERT_EQ(prebuffer_frames, BUF_BASE_SIZE * PREBUFFER_FACTOR);
    ASSERT_EQ(got, BUF_BASE_SIZE);

    for (uint32_t i = 0; i < 300; i++) {
      long int frames = BUF_BASE_SIZE;
      if (i != 0 && (i % 100) == 1) {
        // Once in a while, the output thread misses its deadline.
        // The input thread still produces data, so it ends up accumulating.
        // Simulate this by providing a much bigger input buffer. Check that the
        // sequence is now unaligned, meaning we've dropped data to keep
        // everything in sync.
        seq_idx = seq(input_buffer_glitch.data(), input_channels, seq_idx,
                      BUF_BASE_SIZE * UNDERRUN_FACTOR);
        frames = BUF_BASE_SIZE * UNDERRUN_FACTOR;
        got =
            cubeb_resampler_fill(resampler, input_buffer_glitch.data(), &frames,
                                 output_buffer.data(), BUF_BASE_SIZE);
        is_seq(output_buffer.data(), 2, BUF_BASE_SIZE, output_seq_idx);
        output_seq_idx += BUF_BASE_SIZE;
      } else if (i != 0 && (i % 100) == 2) {
        // On the next iteration, the sequence should be broken
        seq_idx = seq(input_buffer_normal.data(), input_channels, seq_idx,
                      BUF_BASE_SIZE);
        long normal_input_frame_count = 256;
        got = cubeb_resampler_fill(resampler, input_buffer_normal.data(),
                                   &normal_input_frame_count,
                                   output_buffer.data(), BUF_BASE_SIZE);
        is_not_seq(output_buffer.data(), output_channels, BUF_BASE_SIZE,
                   output_seq_idx);
        // Reclock so that we can use is_seq again.
        output_seq_idx = output_buffer[BUF_BASE_SIZE * output_channels - 1] + 1;
      } else {
        // normal case
        seq_idx = seq(input_buffer_normal.data(), input_channels, seq_idx,
                      BUF_BASE_SIZE);
        long normal_input_frame_count = 256;
        got = cubeb_resampler_fill(resampler, input_buffer_normal.data(),
                                   &normal_input_frame_count,
                                   output_buffer.data(), BUF_BASE_SIZE);
        is_seq(output_buffer.data(), output_channels, BUF_BASE_SIZE,
               output_seq_idx);
        output_seq_idx += BUF_BASE_SIZE;
      }
      ASSERT_EQ(got, BUF_BASE_SIZE);
    }

    cubeb_resampler_destroy(resampler);
  }
}

static long
passthrough_resampler_fill_eq_input(cubeb_stream * stream, void * user_ptr,
                                    void const * input_buffer,
                                    void * output_buffer, long nframes)
{
  // gtest does not support using ASSERT_EQ and friends in a
  // function that returns a value.
  [nframes, input_buffer]() {
    ASSERT_EQ(nframes, 32);
    const float * input = static_cast<const float *>(input_buffer);
    for (int i = 0; i < 64; ++i) {
      ASSERT_FLOAT_EQ(input[i], 0.01 * i);
    }
  }();
  return nframes;
}

TEST(cubeb, passthrough_resampler_fill_eq_input)
{
  uint32_t channels = 2;
  uint32_t sample_rate = 44100;
  passthrough_resampler<float> resampler =
      passthrough_resampler<float>(nullptr, passthrough_resampler_fill_eq_input,
                                   nullptr, channels, sample_rate);

  long input_frame_count = 32;
  long output_frame_count = 32;
  float input[64] = {};
  float output[64] = {};
  for (uint32_t i = 0; i < input_frame_count * channels; ++i) {
    input[i] = 0.01 * i;
  }
  long got =
      resampler.fill(input, &input_frame_count, output, output_frame_count);
  ASSERT_EQ(got, output_frame_count);
  // Input frames used must be equal to output frames.
  ASSERT_EQ(input_frame_count, output_frame_count);
}

static long
passthrough_resampler_fill_short_input(cubeb_stream * stream, void * user_ptr,
                                       void const * input_buffer,
                                       void * output_buffer, long nframes)
{
  // gtest does not support using ASSERT_EQ and friends in a
  // function that returns a value.
  [nframes, input_buffer]() {
    ASSERT_EQ(nframes, 32);
    const float * input = static_cast<const float *>(input_buffer);
    // First part contains the input
    for (int i = 0; i < 32; ++i) {
      ASSERT_FLOAT_EQ(input[i], 0.01 * i);
    }
    // missing part contains silence
    for (int i = 32; i < 64; ++i) {
      ASSERT_FLOAT_EQ(input[i], 0.0);
    }
  }();
  return nframes;
}

TEST(cubeb, passthrough_resampler_fill_short_input)
{
  uint32_t channels = 2;
  uint32_t sample_rate = 44100;
  passthrough_resampler<float> resampler = passthrough_resampler<float>(
      nullptr, passthrough_resampler_fill_short_input, nullptr, channels,
      sample_rate);

  long input_frame_count = 16;
  long output_frame_count = 32;
  float input[64] = {};
  float output[64] = {};
  for (uint32_t i = 0; i < input_frame_count * channels; ++i) {
    input[i] = 0.01 * i;
  }
  long got =
      resampler.fill(input, &input_frame_count, output, output_frame_count);
  ASSERT_EQ(got, output_frame_count);
  // Input frames used are less than the output frames due to glitch.
  ASSERT_EQ(input_frame_count, output_frame_count - 16);
}

static long
passthrough_resampler_fill_input_left(cubeb_stream * stream, void * user_ptr,
                                      void const * input_buffer,
                                      void * output_buffer, long nframes)
{
  // gtest does not support using ASSERT_EQ and friends in a
  // function that returns a value.
  int iteration = *static_cast<int *>(user_ptr);
  if (iteration == 1) {
    [nframes, input_buffer]() {
      ASSERT_EQ(nframes, 32);
      const float * input = static_cast<const float *>(input_buffer);
      for (int i = 0; i < 64; ++i) {
        ASSERT_FLOAT_EQ(input[i], 0.01 * i);
      }
    }();
  } else if (iteration == 2) {
    [nframes, input_buffer]() {
      ASSERT_EQ(nframes, 32);
      const float * input = static_cast<const float *>(input_buffer);
      for (int i = 0; i < 32; ++i) {
        // First part contains the reamaining input samples from previous
        // iteration (since they were more).
        ASSERT_FLOAT_EQ(input[i], 0.01 * (i + 64));
        // next part contains the new buffer
        ASSERT_FLOAT_EQ(input[i + 32], 0.01 * i);
      }
    }();
  } else if (iteration == 3) {
    [nframes, input_buffer]() {
      ASSERT_EQ(nframes, 32);
      const float * input = static_cast<const float *>(input_buffer);
      for (int i = 0; i < 32; ++i) {
        // First part (16 frames) contains the reamaining input samples
        // from previous iteration (since they were more).
        ASSERT_FLOAT_EQ(input[i], 0.01 * (i + 32));
      }
      for (int i = 0; i < 16; ++i) {
        // next part (8 frames) contains the new input buffer.
        ASSERT_FLOAT_EQ(input[i + 32], 0.01 * i);
        // last part (8 frames) contains silence.
        ASSERT_FLOAT_EQ(input[i + 32 + 16], 0.0);
      }
    }();
  }
  return nframes;
}

TEST(cubeb, passthrough_resampler_fill_input_left)
{
  const uint32_t channels = 2;
  const uint32_t sample_rate = 44100;
  int iteration = 0;
  passthrough_resampler<float> resampler = passthrough_resampler<float>(
      nullptr, passthrough_resampler_fill_input_left, &iteration, channels,
      sample_rate);

  long input_frame_count = 48; // 32 + 16
  const long output_frame_count = 32;
  float input[96] = {};
  float output[64] = {};
  for (uint32_t i = 0; i < input_frame_count * channels; ++i) {
    input[i] = 0.01 * i;
  }

  // 1st iteration, add the extra input.
  iteration = 1;
  long got =
      resampler.fill(input, &input_frame_count, output, output_frame_count);
  ASSERT_EQ(got, output_frame_count);
  // All provided input frames are reported as consumed.
  ASSERT_EQ(input_frame_count, 48);
  ASSERT_EQ(resampler.input_needed_for_output(output_frame_count), 16);

  // 2st iteration, use the extra input from previous iteration,
  // 16 frames are remaining in the input buffer.
  input_frame_count = 32; // we need 16 input frames but we get more;
  iteration = 2;
  got = resampler.fill(input, &input_frame_count, output, output_frame_count);
  ASSERT_EQ(got, output_frame_count);
  // Input frames used must be equal to output frames.
  ASSERT_EQ(input_frame_count, output_frame_count);
  ASSERT_EQ(resampler.input_needed_for_output(output_frame_count), 16);

  // 3rd iteration, use the extra input from previous iteration.
  // 16 frames are remaining in the input buffer.
  input_frame_count = 16 - 8; // We need 16 more input frames but we only get 8.
  iteration = 3;
  got = resampler.fill(input, &input_frame_count, output, output_frame_count);
  ASSERT_EQ(got, output_frame_count);
  // All provided input frames are reported as consumed (silence pads the rest).
  ASSERT_EQ(input_frame_count, 8);
  ASSERT_EQ(resampler.input_needed_for_output(output_frame_count), 24);
}

struct input_queue_state {
  long frames_provided = 0;
  long frames_seen = 0;
};

static long
input_queue_cb(cubeb_stream *, void * ptr, const void * in, void * out, long n)
{
  if (in) {
    static_cast<input_queue_state *>(ptr)->frames_seen += n;
  }
  memset(out, 0, n * sizeof(float));
  return n;
}

struct duplex_underrun_state {
  long expected_callback_frames = 0;
  long real_input_frames = 0;
  long callback_count = 0;
  long last_callback_frames = 0;
};

static long
backend_duplex_underrun_cb(cubeb_stream *, void * ptr, const void * in,
                           void * out, long n)
{
  duplex_underrun_state * state = static_cast<duplex_underrun_state *>(ptr);
  state->callback_count++;
  state->last_callback_frames = n;

  EXPECT_NE(in, nullptr);
  EXPECT_NE(out, nullptr);
  EXPECT_EQ(n, state->expected_callback_frames);

  const float * input = static_cast<const float *>(in);
  for (long i = 0; i < std::min(n, state->real_input_frames); i++) {
    EXPECT_EQ(input[i], 1.0f);
  }
  for (long i = state->real_input_frames; i < n; i++) {
    EXPECT_EQ(input[i], 0.0f);
  }

  float * output = static_cast<float *>(out);
  std::fill(output, output + n, 0.0f);
  return n;
}

TEST(cubeb, resampler_speex_input_queue)
{
  // input_rate == target_rate != output_rate: exercises fill_internal_duplex
  // with input_processor == nullptr, which uses input_queue for buffering.
  cubeb_stream_params in_p, out_p;
  in_p.format = out_p.format = CUBEB_SAMPLE_FLOAT32NE;
  in_p.channels = out_p.channels = 1;
  in_p.rate = 44100;
  out_p.rate = 48000;
  in_p.prefs = out_p.prefs = CUBEB_STREAM_PREF_NONE;

  input_queue_state state;
  cubeb_resampler * r = cubeb_resampler_create(
      nullptr, &in_p, &out_p, 44100, input_queue_cb, &state,
      CUBEB_RESAMPLER_QUALITY_VOIP, CUBEB_RESAMPLER_RECLOCK_NONE);
  ASSERT_NE(r, nullptr);

  const long out_chunk = 480;
  std::vector<float> in_buf(1024);
  std::vector<float> out_buf(out_chunk);

  for (int i = 0; i < 500; i++) {
    long frames_to_provide =
        cubeb_resampler_input_needed_for_output(r, out_chunk);
    ASSERT_GE(frames_to_provide, 0);
    if ((long)in_buf.size() < frames_to_provide) {
      in_buf.resize(frames_to_provide);
    }
    state.frames_provided += frames_to_provide;
    long in_count = frames_to_provide;
    long got = cubeb_resampler_fill(r, in_buf.data(), &in_count, out_buf.data(),
                                    out_chunk);
    ASSERT_EQ(got, out_chunk);
    ASSERT_EQ(in_count, frames_to_provide);

    cubeb_resampler_stats stats = cubeb_resampler_stats_get(r);
    EXPECT_LE(stats.input_input_buffer_size, 20u);
  }

  EXPECT_LE(state.frames_seen, state.frames_provided);
  EXPECT_GE(state.frames_seen,
            state.frames_provided - (long)min_buffered_audio_frame(in_p.rate));

  cubeb_resampler_destroy(r);
}

TEST(cubeb, resampler_passthrough_duplex_capture_underrun_pads_input)
{
  // Same backend-style short capture block as the Speex input-queue test, but
  // with input/output/target rates matching so cubeb_resampler_create uses the
  // passthrough resampler. Duplex backends treat a short output fill as drain,
  // so capture underruns must not make fill return fewer than requested.
  cubeb_stream_params in_p, out_p;
  in_p.format = out_p.format = CUBEB_SAMPLE_FLOAT32NE;
  in_p.channels = out_p.channels = 1;
  in_p.rate = out_p.rate = 48000;
  in_p.prefs = out_p.prefs = CUBEB_STREAM_PREF_NONE;

  duplex_underrun_state state;
  cubeb_resampler * r = cubeb_resampler_create(
      nullptr, &in_p, &out_p, 48000, backend_duplex_underrun_cb, &state,
      CUBEB_RESAMPLER_QUALITY_VOIP, CUBEB_RESAMPLER_RECLOCK_NONE);
  ASSERT_NE(r, nullptr);

  const long out_chunk = 480;
  const long short_input = out_chunk - 60;
  state.expected_callback_frames =
      cubeb_resampler_input_needed_for_output(r, out_chunk);
  state.real_input_frames = short_input;
  ASSERT_EQ(state.expected_callback_frames, out_chunk);

  std::vector<float> in_buf(short_input, 1.0f);
  std::vector<float> out_buf(out_chunk);
  long in_count = short_input;
  long got = cubeb_resampler_fill(r, in_buf.data(), &in_count, out_buf.data(),
                                  out_chunk);

  EXPECT_EQ(in_count, short_input);
  EXPECT_EQ(state.callback_count, 1);
  EXPECT_EQ(state.last_callback_frames, state.expected_callback_frames);
  EXPECT_EQ(got, out_chunk);

  cubeb_resampler_destroy(r);
}

TEST(cubeb, resampler_duplex_capture_underrun_pads_input_queue)
{
  // Backend-style duplex call: the input side provides the frames it captured,
  // which can be less than the output resampler needs for the requested output.
  // Duplex backends treat a short output fill as drain, so capture underruns
  // must not make fill return fewer than requested.
  cubeb_stream_params in_p, out_p;
  in_p.format = out_p.format = CUBEB_SAMPLE_FLOAT32NE;
  in_p.channels = out_p.channels = 1;
  in_p.rate = 48000;
  out_p.rate = 44100;
  in_p.prefs = out_p.prefs = CUBEB_STREAM_PREF_NONE;

  duplex_underrun_state state;
  cubeb_resampler * r = cubeb_resampler_create(
      nullptr, &in_p, &out_p, 48000, backend_duplex_underrun_cb, &state,
      CUBEB_RESAMPLER_QUALITY_VOIP, CUBEB_RESAMPLER_RECLOCK_NONE);
  ASSERT_NE(r, nullptr);

  const long out_chunk = 441;
  const long duration_matched_input = 480;
  const long short_input = duration_matched_input - 60;
  state.expected_callback_frames =
      cubeb_resampler_input_needed_for_output(r, out_chunk);
  state.real_input_frames = short_input;
  ASSERT_GT(state.expected_callback_frames, short_input);

  std::vector<float> in_buf(short_input, 1.0f);
  std::vector<float> out_buf(out_chunk);
  long in_count = short_input;
  long got = cubeb_resampler_fill(r, in_buf.data(), &in_count, out_buf.data(),
                                  out_chunk);

  EXPECT_EQ(in_count, short_input);
  EXPECT_EQ(state.callback_count, 1);
  EXPECT_EQ(state.last_callback_frames, state.expected_callback_frames);
  EXPECT_EQ(got, out_chunk);

  cubeb_resampler_destroy(r);
}

static long
input_error_cb(cubeb_stream *, void *, const void * in, void * out, long n)
{
  EXPECT_NE(in, nullptr);
  EXPECT_EQ(out, nullptr);
  EXPECT_GT(n, 0);
  return CUBEB_ERROR;
}

TEST(cubeb, resampler_input_error)
{
  cubeb_stream_params in_p;
  in_p.format = CUBEB_SAMPLE_FLOAT32NE;
  in_p.channels = 1;
  in_p.rate = 48000;
  in_p.prefs = CUBEB_STREAM_PREF_NONE;

  cubeb_resampler * r = cubeb_resampler_create(
      nullptr, &in_p, nullptr, 44100, input_error_cb, nullptr,
      CUBEB_RESAMPLER_QUALITY_VOIP, CUBEB_RESAMPLER_RECLOCK_NONE);
  ASSERT_NE(r, nullptr);

  std::vector<float> in_buf(480);
  long in_count = in_buf.size();
  long got = cubeb_resampler_fill(r, in_buf.data(), &in_count, nullptr, 0);
  EXPECT_EQ(got, CUBEB_ERROR);
  EXPECT_EQ(in_count, (long)in_buf.size());

  cubeb_resampler_destroy(r);
}

TEST(cubeb, individual_methods)
{
  const uint32_t channels = 2;
  const uint32_t sample_rate = 44100;
  const uint32_t frames = 256;

  cubeb_resampler_speex_one_way<float> one_way(
      channels, sample_rate, sample_rate, CUBEB_RESAMPLER_QUALITY_DEFAULT);
  ASSERT_EQ(one_way.input_needed_for_output(0), 0u);

  float buffer[channels * frames] = {0.0};
  // Add all frames in the resampler's internal buffer.
  one_way.input(buffer, frames);
  // Ask for less than the existing frames, this would create a uint overflow
  // without the fix.
  uint32_t frames_needed = one_way.input_needed_for_output(0);
  ASSERT_EQ(frames_needed, 0u);
}

TEST(cubeb, input_needed_for_output_sufficiency)
{
  // For various rate pairs, verify that feeding exactly
  // input_needed_for_output(N) frames always produces at least N output frames.
  const uint32_t test_rates[] = {8000, 16000, 32000, 44100, 48000, 96000};
  const uint32_t test_blocks[] = {128, 256, 512, 1024};
  const int iterations = 200;

  for (uint32_t source_rate : test_rates) {
    for (uint32_t target_rate : test_rates) {
      if (source_rate == target_rate) {
        continue;
      }
      for (uint32_t block_size : test_blocks) {
        cubeb_resampler_speex_one_way<float> resampler(
            1, source_rate, target_rate,
            to_speex_quality(CUBEB_RESAMPLER_QUALITY_DEFAULT));

        std::vector<float> input_buf(block_size * 16);
        std::vector<float> output_buf(block_size);

        for (int i = 0; i < iterations; i++) {
          uint32_t needed = resampler.input_needed_for_output(block_size);
          ASSERT_LE(needed, input_buf.size());
          resampler.input(input_buf.data(), needed);
          size_t got = resampler.output(output_buf.data(), block_size);
          ASSERT_EQ(got, block_size)
              << "source=" << source_rate << " target=" << target_rate
              << " block=" << block_size << " iter=" << i
              << " needed=" << needed;
        }
      }
    }
  }
}

struct sine_wave_state {
  float frequency;
  int sample_rate;
  size_t count = 0;
  sine_wave_state(float freq, int rate) : frequency(freq), sample_rate(rate) {}
};

long
data_cb(cubeb_stream * stream, void * user_ptr, void const * input_buffer,
        void * output_buffer, long nframes)
{
  sine_wave_state * state = static_cast<sine_wave_state *>(user_ptr);
  float * out = static_cast<float *>(output_buffer);
  double phase_increment = 2.0f * M_PI * state->frequency / state->sample_rate;

  for (int i = 0; i < nframes; i++) {
    float sample = sin(phase_increment * state->count);
    state->count++;
    out[i] = sample * 0.8;
  }
  return nframes;
}

// This implements 4.6.2 from "Standard for Digitizing Waveform Recorders"
// (in particular Annex A), then returns the estimated amplitude, phase, and the
// sum of squared error relative to a sine wave sampled at `sample_rate` and of
// frequency `frequency`. This is also described in "Numerical methods for
// engineers" chapter 19.1, and explained at
// https://www.youtube.com/watch?v=afQszl_OwKo and videos of the same series.
// In practice here we're sending a perfect 1khz sine wave into a good
// resampler, and despite the resampling ratio being quite extreme sometimes,
// we're expecting a very good fit.
float
fit_sine(const std::vector<float> & signal, float sample_rate, float frequency,
         float & out_amplitude, float & out_phase)
{
  // The formulation below is exact for samples spanning an integer number of
  // periods. It can be important for `signal` to be trimmed to an integer
  // number of periods if it doesn't contain a lot of periods.
  double phase_incr = 2.0 * M_PI * frequency / sample_rate;

  double sum_cos = 0.0;
  double sum_sin = 0.0;
  for (size_t i = 0; i < signal.size(); ++i) {
    double c = std::cos(phase_incr * static_cast<double>(i));
    double s = std::sin(phase_incr * static_cast<double>(i));
    sum_cos += signal[i] * c;
    sum_sin += signal[i] * s;
  }

  double amplitude = 2.0f * std::sqrt(sum_cos * sum_cos + sum_sin * sum_sin) /
                     static_cast<double>(signal.size());
  double phi = std::atan2(sum_cos, sum_sin);

  out_amplitude = amplitude;
  out_phase = phi;

  // Compute sum of squared errors relative to the fitted sine wave
  double sse = 0.0;
  for (size_t i = 0; i < signal.size(); ++i) {
    // Use known amplitude here instead instead of the from the fitted function.
    double fit = 0.8 * std::sin(phase_incr * i + phi);
    double diff = signal[i] - fit;
    sse += diff * diff;
  }

  return sse;
}

// Finds the offset of the start of an input_freq sine wave sampled at
// target_rate in data. Remove the leading silence from data.
size_t
find_sine_start(const std::vector<float> & data, float input_freq,
                float target_rate)
{
  const size_t POINTS = 10;
  size_t skipped = 0;

  while (skipped + POINTS < data.size()) {
    double phase = 0;
    double phase_increment = 2.0f * M_PI * input_freq / target_rate;
    bool fits_sine = true;

    for (size_t i = 0; i < POINTS; i++) {
      float expected = sin(phase) * 0.8;
      float actual = data[skipped + i];
      if (fabs(expected - actual) > 0.1) {
        // doesn't fit a sine, skip to next start point
        fits_sine = false;
        break;
      }
      phase += phase_increment;
      if (phase > 2.0f * M_PI) {
        phase -= 2.0f * M_PI;
      }
    }

    if (!fits_sine) {
      skipped++;
      continue;
    }

    // Found the start of the sine wave
    size_t sine_start = skipped;
    return sine_start;
  }

  return skipped;
}

// This class tracks the monotonicity of a certain value, and reports if it
// increases too much monotonically.
struct monotonic_state {
  explicit monotonic_state(const char * what, int source_rate, int target_rate,
                           int block_size)
      : what(what), source_rate(source_rate), target_rate(target_rate),
        block_size(block_size)
  {
  }
  ~monotonic_state()
  {
    // Only flag if there has been a meaningful increase in buffering. Do
    // not warn if the buffering was constant and small.
    if (monotonic && max_value && max_value != max_step) {
      ADD_FAILURE() << what
                    << " is monotonically increasing, max: " << max_value
                    << ", max_step: " << max_step << ", in: " << source_rate
                    << "Hz, out: " << target_rate
                    << "Hz, block_size: " << block_size;
    }
    constexpr size_t BUFFER_SIZE_THRESHOLD = 20;
    EXPECT_LE(max_value, BUFFER_SIZE_THRESHOLD)
        << what << ", in: " << source_rate << "Hz, out: " << target_rate
        << "Hz, block_size: " << block_size << ", max_step: " << max_step;
  }
  void set_new_value(size_t new_value)
  {
    if (new_value < value) {
      monotonic = false;
    } else {
      max_step = std::max(max_step, new_value - value);
    }
    value = new_value;
    max_value = std::max(value, max_value);
  }
  // Textual representation of this measurement
  const char * what;
  // Resampler parameters for this test case
  int source_rate = 0;
  int target_rate = 0;
  int block_size = 0;
  // Current buffering value
  size_t value = 0;
  // Max buffering value increment
  size_t max_step = 0;
  // Max buffering value observerd
  size_t max_value = 0;
  // Whether the value has only increased or not
  bool monotonic = true;
};

// Setting this to 1 dumps a bunch of wave file to the local directory for
// manual inspection of the resampled output
constexpr int DUMP_OUTPUT = 0;

// Source and target sample-rates in Hz, typical values.
const int rates[] = {16000, 32000, 44100, 48000, 96000, 192000, 384000};
// Block size in frames, except the first element, that is in millisecond
// Power of two are typical on Windows WASAPI IAudioClient3, macOS,
// Linux Pipewire and Jack. 10ms is typical on Windows IAudioClient and
// IAudioClient2. 96, 192 are not uncommon on some Android devices.
constexpr int WASAPI_MS_BLOCK = 10;
const int block_sizes[] = {WASAPI_MS_BLOCK, 96, 128, 192, 256, 512, 1024, 2048};
#ifdef THOROUGH_TESTING
const int input_duplex_rates[] = {16000, 32000,  44100, 48000,
                                  96000, 192000, 384000};
const int input_duplex_block_sizes[] = {
    WASAPI_MS_BLOCK, 96, 128, 192, 256, 512, 1024, 2048};
#else
const int input_duplex_rates[] = {16000, 44100, 48000, 96000, 384000};
const int input_duplex_block_sizes[] = {WASAPI_MS_BLOCK, 96, 128, 192, 512};
#endif
// Enough iterations to catch rounding/drift issues, but not too many to avoid
// having a test that is too long to run.
constexpr int ITERATION_COUNT = 1000;
// 1 kHz input sine wave
const float input_freq = 1000.0f;

struct ThreadPool {
  std::vector<std::thread> workers;
  std::queue<std::function<void()>> tasks;
  std::mutex queue_mutex;
  std::condition_variable condition;
  bool stop;

  ThreadPool(size_t threads) : stop(false)
  {
    for (size_t i = 0; i < threads; ++i) {
      workers.emplace_back([this] {
        while (true) {
          std::function<void()> task;
          {
            std::unique_lock<std::mutex> lock(queue_mutex);
            condition.wait(lock, [this] { return stop || !tasks.empty(); });
            if (stop && tasks.empty())
              return;
            task = std::move(tasks.front());
            tasks.pop();
          }
          task();
        }
      });
    }
  }

  void enqueue(std::function<void()> task)
  {
    {
      std::unique_lock<std::mutex> lock(queue_mutex);
      tasks.push(std::move(task));
    }
    condition.notify_one();
  }

  ~ThreadPool()
  {
    {
      std::unique_lock<std::mutex> lock(queue_mutex);
      stop = true;
    }
    condition.notify_all();
    for (std::thread & worker : workers) {
      worker.join();
    }
  }
};

static void
run_test(int source_rate, int target_rate, int block_size)
{
  int effective_block_size = block_size;
  // special case: Windows/WASAPI works in blocks of 10ms regardless of
  // the rate.
  if (effective_block_size == WASAPI_MS_BLOCK) {
    effective_block_size = target_rate / 100; // 10ms
  }
  sine_wave_state state(input_freq, source_rate);
  cubeb_stream_params out_params = {};
  out_params.channels = 1;
  out_params.rate = target_rate;
  out_params.format = CUBEB_SAMPLE_FLOAT32NE;

  cubeb_audio_dump_session_t session = nullptr;
  cubeb_audio_dump_stream_t dump_stream = nullptr;
  if constexpr (DUMP_OUTPUT) {
    cubeb_audio_dump_init(&session);
    char buf[256];
    snprintf(buf, 256, "test-%dHz-to-%dhz-%d-block.wav", source_rate,
             target_rate, effective_block_size);
    cubeb_audio_dump_stream_init(session, &dump_stream, out_params, buf);
    cubeb_audio_dump_start(session);
  }
  cubeb_resampler * resampler = cubeb_resampler_create(
      nullptr, nullptr, &out_params, source_rate, data_cb, &state,
      CUBEB_RESAMPLER_QUALITY_DEFAULT, CUBEB_RESAMPLER_RECLOCK_NONE);
  ASSERT_NE(resampler, nullptr);

  std::vector<float> data(effective_block_size * out_params.channels);
  int i = ITERATION_COUNT;
  // For now this only tests the output side (out_... measurements).
  //  We could expect the resampler to be symmetrical, but we could
  //  test both sides at once.
  // - ..._in is the input buffer of the resampler, containing
  // unresampled  frames
  // - ..._out is the output buffer, containing resampled frames.
  monotonic_state in_in_max("in_in", source_rate, target_rate,
                            effective_block_size);
  monotonic_state in_out_max("in_out", source_rate, target_rate,
                             effective_block_size);
  monotonic_state out_in_max("out_in", source_rate, target_rate,
                             effective_block_size);
  monotonic_state out_out_max("out_out", source_rate, target_rate,
                              effective_block_size);

  std::vector<float> resampled;
  resampled.reserve(ITERATION_COUNT * effective_block_size *
                    out_params.channels);
  while (i--) {
    int64_t got = cubeb_resampler_fill(resampler, nullptr, nullptr, data.data(),
                                       effective_block_size);
    ASSERT_EQ(got, effective_block_size);
    cubeb_resampler_stats stats = cubeb_resampler_stats_get(resampler);

    resampled.insert(resampled.end(), data.begin(), data.end());

    in_in_max.set_new_value(stats.input_input_buffer_size);
    in_out_max.set_new_value(stats.input_output_buffer_size);
    out_in_max.set_new_value(stats.output_input_buffer_size);
    out_out_max.set_new_value(stats.output_output_buffer_size);
  }

  cubeb_resampler_destroy(resampler);

  // Example of an error, off by one every block or so, resulting in a
  // silent sample. This is enough to make all the tests fail.
  //
  // for (uint32_t i = 0; i < resampled.size(); i++) {
  //   if (!(i % (effective_block_size))) {
  //     resampled[i] = 0.0;
  //   }
  // }

  // This roughly finds the start of the sine wave and strips it from
  // data.
  size_t skipped = 0;
  skipped = find_sine_start(resampled, input_freq, target_rate);

  resampled.erase(resampled.begin(), resampled.begin() + skipped);

  if constexpr (DUMP_OUTPUT) {
    cubeb_audio_dump_write(dump_stream, resampled.data(), resampled.size());
  }

  float amplitude = 0;
  float phase = 0;

  // Fit our resampled sine wave, get an MSE value
  double sse = fit_sine(resampled, target_rate, input_freq, amplitude, phase);
  double mse = sse / resampled.size();

  // Code to print JSON to plot externally
  // printf("\t[%d,%d,%d,%.10e,%lf,%lf],\n", source_rate, target_rate,
  //        effective_block_size, mse, amplitude, phase);

  // Value found after running the tests on Linux x64
  ASSERT_LT(mse, 3.22e-07);

  if constexpr (DUMP_OUTPUT) {
    cubeb_audio_dump_stop(session);
    cubeb_audio_dump_stream_shutdown(session, dump_stream);
    cubeb_audio_dump_shutdown(session);
  }
}

static long
data_cb_ignore_input(cubeb_stream *, void * user_ptr, const void *,
                     void * output_buffer, long nframes)
{
  if (!output_buffer) {
    return nframes;
  }
  sine_wave_state * state = static_cast<sine_wave_state *>(user_ptr);
  float * out = static_cast<float *>(output_buffer);
  double phase_increment = 2.0 * M_PI * state->frequency / state->sample_rate;
  for (int i = 0; i < nframes; i++) {
    out[i] = static_cast<float>(sin(phase_increment * state->count) * 0.8);
    state->count++;
  }
  return nframes;
}

static void
run_test_duplex(int input_rate, int output_rate, int target_rate,
                int block_size)
{
  int effective_block_size = block_size;
  if (effective_block_size == WASAPI_MS_BLOCK) {
    effective_block_size = target_rate / 100;
  }

  sine_wave_state state(input_freq, target_rate);

  cubeb_stream_params in_params = {};
  in_params.channels = 1;
  in_params.rate = input_rate;
  in_params.format = CUBEB_SAMPLE_FLOAT32NE;

  cubeb_stream_params out_params = {};
  out_params.channels = 1;
  out_params.rate = output_rate;
  out_params.format = CUBEB_SAMPLE_FLOAT32NE;

  cubeb_resampler * resampler = cubeb_resampler_create(
      nullptr, &in_params, &out_params, target_rate, data_cb_ignore_input,
      &state, CUBEB_RESAMPLER_QUALITY_DEFAULT, CUBEB_RESAMPLER_RECLOCK_NONE);
  ASSERT_NE(resampler, nullptr);

  std::vector<float> in_data;
  std::vector<float> out_data(effective_block_size);

  monotonic_state in_in_max("in_in", input_rate, target_rate,
                            effective_block_size);
  monotonic_state in_out_max("in_out", input_rate, target_rate,
                             effective_block_size);
  monotonic_state out_in_max("out_in", output_rate, target_rate,
                             effective_block_size);
  monotonic_state out_out_max("out_out", output_rate, target_rate,
                              effective_block_size);

  for (int i = 0; i < ITERATION_COUNT; i++) {
    long frames_needed = cubeb_resampler_input_needed_for_output(
        resampler, effective_block_size);
    ASSERT_GE(frames_needed, 0);
    if ((long)in_data.size() < frames_needed) {
      in_data.resize(frames_needed);
    }
    long in_count = frames_needed;
    long got = cubeb_resampler_fill(resampler, in_data.data(), &in_count,
                                    out_data.data(), effective_block_size);
    ASSERT_EQ(got, effective_block_size);
    ASSERT_EQ(in_count, frames_needed);

    cubeb_resampler_stats stats = cubeb_resampler_stats_get(resampler);
    in_in_max.set_new_value(stats.input_input_buffer_size);
    in_out_max.set_new_value(stats.input_output_buffer_size);
    out_in_max.set_new_value(stats.output_input_buffer_size);
    out_out_max.set_new_value(stats.output_output_buffer_size);
  }

  cubeb_resampler_destroy(resampler);
}

static long
data_cb_input_only(cubeb_stream *, void *, const void *, void *, long n)
{
  return n;
}

static void
run_test_input(int input_rate, int target_rate, int block_size)
{
  int effective_block_size = block_size;
  if (effective_block_size == WASAPI_MS_BLOCK) {
    effective_block_size = input_rate / 100;
  }

  cubeb_stream_params in_params = {};
  in_params.channels = 1;
  in_params.rate = input_rate;
  in_params.format = CUBEB_SAMPLE_FLOAT32NE;

  cubeb_resampler * resampler = cubeb_resampler_create(
      nullptr, &in_params, nullptr, target_rate, data_cb_input_only, nullptr,
      CUBEB_RESAMPLER_QUALITY_DEFAULT, CUBEB_RESAMPLER_RECLOCK_NONE);
  ASSERT_NE(resampler, nullptr);

  std::vector<float> in_data(effective_block_size);

  monotonic_state in_in_max("in_in", input_rate, target_rate,
                            effective_block_size);
  monotonic_state in_out_max("in_out", input_rate, target_rate,
                             effective_block_size);

  for (int i = 0; i < ITERATION_COUNT; i++) {
    long in_count = effective_block_size;
    long got =
        cubeb_resampler_fill(resampler, in_data.data(), &in_count, nullptr, 0);
    ASSERT_GT(got, 0);
    ASSERT_EQ(in_count, effective_block_size);

    cubeb_resampler_stats stats = cubeb_resampler_stats_get(resampler);
    in_in_max.set_new_value(stats.input_input_buffer_size);
    in_out_max.set_new_value(stats.input_output_buffer_size);
  }

  cubeb_resampler_destroy(resampler);
}

// This tests checks three things:
// - Whenever resampling from a source rate to a target rate with a certain
//  block size, the correct number of frames is provided back from the
//  resampler, to the backend.
// - While resampling, internal buffers are kept under control and aren't
// growing unbounded.
// - The output signal is a 1khz sine (as is the input)
TEST(cubeb, resampler_typical_uses)
{
  cubeb * ctx;
  common_init(&ctx, "Cubeb resampler test");

  size_t concurrency = std::max(1u, std::thread::hardware_concurrency());
  std::condition_variable cv;
  std::mutex mutex;
  size_t task_count = 0;
  size_t completed_task_count = 0;
  const size_t total_task_count =
      array_size(rates) * array_size(rates) * array_size(block_sizes) +
      array_size(input_duplex_rates) * array_size(input_duplex_rates) *
          array_size(input_duplex_block_sizes) +
      array_size(input_duplex_rates) * array_size(input_duplex_rates) *
          array_size(input_duplex_rates) * array_size(input_duplex_block_sizes);
  ThreadPool pool(concurrency);

  auto enqueue_test = [&](std::function<void()> task) {
    {
      std::unique_lock<std::mutex> lock(mutex);
      ++task_count;
    }
    pool.enqueue([&, task] {
      task();
      {
        std::unique_lock<std::mutex> lock(mutex);
        ++completed_task_count;
        --task_count;
        fprintf(stderr, "resampler_typical_uses: %zu/%zu\n",
                completed_task_count, total_task_count);
      }
      cv.notify_one();
    });
  };

  for (int source_rate : rates) {
    for (int target_rate : rates) {
      for (int block_size : block_sizes) {
        enqueue_test([&, source_rate, target_rate, block_size] {
          run_test(source_rate, target_rate, block_size);
        });
      }
    }
  }

  for (int source_rate : input_duplex_rates) {
    for (int target_rate : input_duplex_rates) {
      for (int block_size : input_duplex_block_sizes) {
        enqueue_test([&, source_rate, target_rate, block_size] {
          run_test_input(source_rate, target_rate, block_size);
        });
      }
    }
  }

  for (int source_rate : input_duplex_rates) {
    for (int target_rate : input_duplex_rates) {
      for (int output_rate : input_duplex_rates) {
        for (int block_size : input_duplex_block_sizes) {
          enqueue_test([&, source_rate, target_rate, output_rate, block_size] {
            run_test_duplex(source_rate, output_rate, target_rate, block_size);
          });
        }
      }
    }
  }

  std::unique_lock<std::mutex> lock(mutex);
  cv.wait(lock, [&] { return task_count == 0; });
  cubeb_destroy(ctx);
}
namespace {

const uint32_t reclock_channels = 2;

enum reclock_signal { SIGNAL_SPEECH, SIGNAL_NOISE, SIGNAL_SILENCE };

struct reclock_scenario {
  uint32_t input_rate;
  uint32_t target_rate;
  uint32_t output_rate;
  uint32_t input_block;
  uint32_t output_block;
  double ppm;
  bool jitter;
  bool stall;
  reclock_signal signal;
  double seconds;
  double burst_at = -1.0;
  long burst_frames = 0;
  double merge_every = 0.0;
};

struct reclock_result {
  bool created = false;
  bool outputs_full = true;
  long output_calls = 0;
  long hard_events = 0;
  long hard_events_after_warmup = 0;
  reclock_counters counters;
  long frames_in = 0;
  long frames_handed = 0;
  long cushion_end = 0;
  long target = 0;
  long max_headroom = 0;
  std::vector<double> hard_times;
  reclock_counters warmup_counters;
  std::vector<std::pair<double, long>> target_trace;
};

struct reclock_null_quiet : public reclock_quiet_probe {
  long quiet_prefix(long) const override { return 0; }
};

long
reclock_copy_cb(cubeb_stream * /*stm*/, void * user_ptr, const void * input,
                void * output, long frames)
{
  const uint32_t channels = *static_cast<uint32_t *>(user_ptr);
  if (output) {
    if (input) {
      memcpy(output, input, frames * channels * sizeof(float));
    } else {
      memset(output, 0, frames * channels * sizeof(float));
    }
  }
  return frames;
}

/* Deterministic pseudo-random value in [-1, 1) for a frame and channel. */
double
reclock_noise(long frame, uint32_t channel)
{
  uint64_t x =
      static_cast<uint64_t>(frame) * 2 + channel + 0x9E3779B97F4A7C15ull;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
  x ^= x >> 31;
  return static_cast<double>(x >> 11) / 9007199254740992.0 * 2.0 - 1.0;
}

float
reclock_sample(reclock_signal signal, uint32_t rate, long frame,
               uint32_t channel)
{
  const long cycle = rate / 2;
  const long burst = rate / 5;
  switch (signal) {
  case SIGNAL_SPEECH:
    if (frame % cycle < burst) {
      return 0.251f * static_cast<float>(sin(2.0 * 3.14159265358979323846 *
                                             440.0 * frame / rate));
    }
    return 3e-4f * static_cast<float>(reclock_noise(frame, channel));
  case SIGNAL_NOISE:
    return 0.1f * static_cast<float>(reclock_noise(frame, channel));
  case SIGNAL_SILENCE:
    break;
  }
  return 0.0f;
}

long
reclock_hard_total(const reclock_counters & c)
{
  return c.hard_inserts + c.hard_drops;
}

/* Runs a duplex resampler against a simulated input device whose clock runs
 * at (1 + ppm * 1e-6) times its nominal rate, and an exact output device. */
reclock_result
reclock_simulate(const reclock_scenario & sc)
{
  reclock_result res;
  const uint32_t ch = reclock_channels;
  const double in_rate = sc.input_rate * (1.0 + sc.ppm * 1e-6);

  cubeb_stream_params in_params = {};
  in_params.format = CUBEB_SAMPLE_FLOAT32NE;
  in_params.rate = sc.input_rate;
  in_params.channels = ch;
  in_params.prefs = CUBEB_STREAM_PREF_NONE;
  cubeb_stream_params out_params = in_params;
  out_params.rate = sc.output_rate;

  uint32_t user_channels = ch;
  cubeb_resampler * resampler = cubeb_resampler_create(
      nullptr, &in_params, &out_params, sc.target_rate, reclock_copy_cb,
      &user_channels, CUBEB_RESAMPLER_QUALITY_DEFAULT,
      CUBEB_RESAMPLER_RECLOCK_INPUT);
  if (!resampler) {
    return res;
  }
  res.created = true;
  const reclock_view * view = resampler->reclock_introspect();
  EXPECT_NE(view, nullptr);
  if (!view) {
    cubeb_resampler_destroy(resampler);
    return res;
  }

  std::mt19937 jitter_rng(99);
  std::uniform_real_distribution<double> jitter_dist(-0.0015, 0.0015);
  std::vector<float> pending;
  pending.reserve(sc.input_block * ch);
  std::vector<float> out(sc.output_block * ch);

  long delivered = 0;
  long chunks = 0;
  long out_calls = 0;
  double stall_offset = 0.0;
  bool stalled = false;
  bool burst_done = false;
  bool held = false;
  double next_merge = sc.merge_every;
  bool warmup_taken = false;
  double next_in = sc.input_block / in_rate;
  double next_out = sc.output_block / static_cast<double>(sc.output_rate);

  while (next_out < sc.seconds) {
    if (next_in <= next_out) {
      const double this_in = next_in;
      chunks++;
      const double jitter = sc.jitter ? jitter_dist(jitter_rng) : 0.0;
      next_in = (chunks + 1) * sc.input_block / in_rate + jitter;
      if (sc.merge_every > 0 && !held && this_in >= next_merge) {
        held = true;
        next_merge += sc.merge_every;
        continue;
      }
      long block = sc.input_block * (held ? 2 : 1);
      held = false;
      if (!burst_done && sc.burst_frames > 0 && this_in >= sc.burst_at) {
        block += sc.burst_frames;
        burst_done = true;
      }
      for (long f = delivered; f < delivered + block; f++) {
        for (uint32_t c = 0; c < ch; c++) {
          pending.push_back(reclock_sample(sc.signal, sc.input_rate, f, c));
        }
      }
      delivered += block;
      continue;
    }
    if (sc.stall && !stalled && next_out >= 3.0) {
      stalled = true;
      stall_offset = 0.1;
      next_out += stall_offset;
      continue;
    }

    long count = static_cast<long>(pending.size() / ch);
    if (!warmup_taken && next_out >= 2.0) {
      warmup_taken = true;
      res.warmup_counters = view->counters();
    }
    const long hard_before = reclock_hard_total(view->counters());
    long rv = cubeb_resampler_fill(resampler,
                                   pending.empty() ? nullptr : pending.data(),
                                   &count, out.data(), sc.output_block);
    if (rv != static_cast<long>(sc.output_block)) {
      res.outputs_full = false;
    }
    EXPECT_EQ(count, static_cast<long>(pending.size() / ch));
    pending.clear();

    const long hard_delta = reclock_hard_total(view->counters()) - hard_before;
    res.hard_events += hard_delta;
    if (hard_delta) {
      res.hard_times.push_back(next_out);
    }
    res.target_trace.emplace_back(next_out, view->policy().target());
    if (next_out >= 2.0) {
      res.hard_events_after_warmup += hard_delta;
    }
    out_calls++;
    next_out = (out_calls + 1) * sc.output_block /
                   static_cast<double>(sc.output_rate) +
               stall_offset;
  }

  res.output_calls = out_calls;
  res.counters = view->counters();
  res.frames_in = view->frames_in();
  res.frames_handed = view->frames_handed();
  res.cushion_end = view->frames();
  res.target = view->policy().target();
  res.max_headroom = view->policy().max_headroom();
  cubeb_resampler_destroy(resampler);
  return res;
}

void
expect_frames_conserved(const reclock_result & r)
{
  const reclock_counters & c = r.counters;
  const long inserted =
      c.startup_padded + c.hard_inserted_frames + c.soft_inserted_frames;
  const long dropped =
      c.startup_trimmed + c.hard_dropped_frames + c.soft_dropped_frames;
  EXPECT_EQ(r.frames_in + inserted - dropped - r.frames_handed, r.cushion_end);
  EXPECT_GE(r.cushion_end, 0);
}

struct reclock_topology {
  uint32_t input_rate;
  uint32_t target_rate;
  uint32_t output_rate;
};

const reclock_topology reclock_topologies[] = {
    {48000, 48000, 48000},
    {44100, 48000, 48000},
    {48000, 48000, 44100},
    {44100, 48000, 44100},
};

struct reclock_blocks {
  uint32_t input;
  uint32_t output;
};

const reclock_blocks reclock_block_pairs[] = {
    {128, 128},
    {512, 512},
    {441, 512},
    {512, 128},
};

struct reclock_params_guard {
  ~reclock_params_guard()
  {
    cubeb_resampler_set_reclock_params(20, 60, -50.0f, 1);
  }
};

} // namespace

TEST(cubeb, reclock_params_clamp)
{
  reclock_params_guard guard;

  cubeb_resampler_set_reclock_params(0, 0, -200.0f, 7);
  reclock_params p = get_reclock_params(48000);
  EXPECT_EQ(p.target_ms, 1u);
  EXPECT_EQ(p.max_ms, 6u);
  EXPECT_FLOAT_EQ(p.silence_threshold_dbfs, -120.0f);
  EXPECT_EQ(p.mode, reclock_mode_hard);

  cubeb_resampler_set_reclock_params(900, 5000, 3.0f, 1);
  p = get_reclock_params(48000);
  EXPECT_EQ(p.target_ms, 500u);
  EXPECT_EQ(p.max_ms, 1000u);
  EXPECT_FLOAT_EQ(p.silence_threshold_dbfs, 0.0f);
  EXPECT_EQ(p.mode, reclock_mode_silence_aware);

  cubeb_resampler_set_reclock_params(30, 10, -40.0f, 0);
  p = get_reclock_params(48000);
  EXPECT_EQ(p.target_ms, 30u);
  EXPECT_EQ(p.max_ms, 35u);
  EXPECT_FLOAT_EQ(p.silence_threshold_dbfs, -40.0f);
  EXPECT_EQ(p.mode, reclock_mode_hard);
}

TEST(cubeb, reclock_only_wraps_input_duplex)
{
  cubeb_stream_params in_params = {};
  in_params.format = CUBEB_SAMPLE_FLOAT32NE;
  in_params.rate = 44100;
  in_params.channels = 2;
  in_params.prefs = CUBEB_STREAM_PREF_NONE;
  cubeb_stream_params out_params = in_params;
  out_params.rate = 48000;
  uint32_t user_channels = 2;

  cubeb_resampler * none = cubeb_resampler_create(
      nullptr, &in_params, &out_params, 48000, reclock_copy_cb, &user_channels,
      CUBEB_RESAMPLER_QUALITY_DEFAULT, CUBEB_RESAMPLER_RECLOCK_NONE);
  ASSERT_NE(none, nullptr);
  EXPECT_EQ(none->reclock_introspect(), nullptr);
  cubeb_resampler_destroy(none);

  cubeb_resampler * input_only = cubeb_resampler_create(
      nullptr, &in_params, nullptr, 48000, reclock_copy_cb, &user_channels,
      CUBEB_RESAMPLER_QUALITY_DEFAULT, CUBEB_RESAMPLER_RECLOCK_INPUT);
  ASSERT_NE(input_only, nullptr);
  EXPECT_EQ(input_only->reclock_introspect(), nullptr);
  cubeb_resampler_destroy(input_only);

  cubeb_resampler * duplex = cubeb_resampler_create(
      nullptr, &in_params, &out_params, 48000, reclock_copy_cb, &user_channels,
      CUBEB_RESAMPLER_QUALITY_DEFAULT, CUBEB_RESAMPLER_RECLOCK_INPUT);
  ASSERT_NE(duplex, nullptr);
  EXPECT_NE(duplex->reclock_introspect(), nullptr);
  cubeb_resampler_destroy(duplex);
}

TEST(cubeb, reclock_policy_sizes_and_window)
{
  reclock_params p = {48000, 20, 60, -50.0f, reclock_mode_hard};
  reclock_policy policy(p);
  reclock_null_quiet quiet;

  policy.decide({512, 512, 512}, quiet);
  EXPECT_EQ(policy.target(), 1072);

  policy.decide({2000, 2512, 512}, quiet);
  EXPECT_EQ(policy.target(), 2560);

  for (int i = 0; i < 1400; i++) {
    policy.decide({0, 1512, 512}, quiet);
  }
  EXPECT_EQ(policy.target(), 960);
  EXPECT_EQ(policy.counters().hard_drops, 0);
  EXPECT_EQ(policy.counters().hard_inserts, 0);

  reclock_policy overflow(p);
  overflow.decide({512, 512, 512}, quiet);
  for (int i = 0; i < 250; i++) {
    overflow.decide({0, 1512, 512}, quiet);
  }
  reclock_action action;
  const long headroom = 5000;
  for (int i = 0; i < 100 && action.type == reclock_action::kind::none; i++) {
    action = overflow.decide({0, 512 + headroom, 512}, quiet);
  }
  EXPECT_EQ(action.type, reclock_action::kind::hard_overflow);
  EXPECT_EQ(action.frames, headroom - overflow.target());

  reclock_policy underrun(p);
  underrun.decide({512, 512, 512}, quiet);
  // Get past the 2 s warm-up, during which an underrun counts as startup.
  const int warmup_callbacks = 2 * p.rate / 512 + 1;
  for (int i = 0; i < warmup_callbacks; i++) {
    underrun.decide({0, 1512, 512}, quiet);
  }
  action = underrun.decide({0, 522, 512}, quiet);
  EXPECT_EQ(action.type, reclock_action::kind::hard_underrun);
  EXPECT_EQ(action.frames, underrun.target() + 512 - 522);
  EXPECT_EQ(underrun.counters().hard_inserts, 1);
}

TEST(cubeb, reclock_underrun_during_warmup_is_startup)
{
  reclock_params p = {48000, 20, 60, -50.0f, reclock_mode_hard};
  reclock_policy policy(p);
  reclock_null_quiet quiet;

  policy.decide({512, 512, 512}, quiet);
  const long padded = policy.counters().startup_padded;
  reclock_action action = policy.decide({0, 522, 512}, quiet);
  EXPECT_EQ(action.type, reclock_action::kind::startup_underrun);
  EXPECT_EQ(action.frames, policy.target() + 512 - 522);
  EXPECT_EQ(policy.counters().startup_padded, padded + action.frames);
  EXPECT_EQ(policy.counters().hard_inserts, 0);
  EXPECT_EQ(policy.counters().hard_inserted_frames, 0);
}

TEST(cubeb, reclock_no_hard_actions_without_drift)
{
  const double ppms[] = {0.0, 5.0, -5.0};
  for (double ppm : ppms) {
    for (const reclock_topology & t : reclock_topologies) {
      for (const reclock_blocks & b : reclock_block_pairs) {
        reclock_scenario sc = {
            t.input_rate, t.target_rate, t.output_rate, b.input,      b.output,
            ppm,          true,          false,         SIGNAL_NOISE, 6.0};
        reclock_result r = reclock_simulate(sc);
        ASSERT_TRUE(r.created);
        EXPECT_TRUE(r.outputs_full);
        EXPECT_EQ(r.hard_events_after_warmup, 0)
            << "ppm " << ppm << " rates " << t.input_rate << "/"
            << t.target_rate << "/" << t.output_rate << " blocks " << b.input
            << "/" << b.output;
        expect_frames_conserved(r);
      }
    }
  }
}

TEST(cubeb, reclock_stall_causes_at_most_two_hard_actions)
{
  reclock_scenario sc = {48000, 48000, 48000, 512,          512,
                         0.0,   true,  true,  SIGNAL_NOISE, 25.0};
  reclock_result r = reclock_simulate(sc);
  ASSERT_TRUE(r.created);
  EXPECT_TRUE(r.outputs_full);
  EXPECT_LE(r.hard_events, 2);
  expect_frames_conserved(r);
}

TEST(cubeb, reclock_silence_aware_corrects_speech_without_hard_actions)
{
  const double ppms[] = {200.0, -200.0};
  for (double ppm : ppms) {
    for (const reclock_topology & t :
         {reclock_topologies[0], reclock_topologies[1]}) {
      reclock_scenario sc = {t.input_rate,  t.target_rate, t.output_rate, 128,
                             128,           ppm,           false,         false,
                             SIGNAL_SPEECH, 60.0};
      reclock_result r = reclock_simulate(sc);
      ASSERT_TRUE(r.created);
      EXPECT_TRUE(r.outputs_full) << "ppm " << ppm << " in " << t.input_rate;
      EXPECT_EQ(r.hard_events_after_warmup, 0)
          << "ppm " << ppm << " in " << t.input_rate;
      EXPECT_GT(
          r.counters.soft_inserted_frames + r.counters.soft_dropped_frames, 0)
          << "ppm " << ppm;
      expect_frames_conserved(r);
    }
  }
}

TEST(cubeb, reclock_silence_aware_speech_512_blocks_long_drift)
{
  reclock_params_guard guard;
  const double ppms[] = {200.0, -200.0};
  for (double ppm : ppms) {
    reclock_scenario sc = {48000, 48000, 48000, 512,           512,
                           ppm,   false, false, SIGNAL_SPEECH, 300.0};
    reclock_result r = reclock_simulate(sc);
    ASSERT_TRUE(r.created);
    EXPECT_TRUE(r.outputs_full);
    EXPECT_EQ(r.hard_events_after_warmup, 0) << "ppm " << ppm;
    EXPECT_GT(r.counters.soft_inserted_frames + r.counters.soft_dropped_frames,
              0)
        << "ppm " << ppm;
    expect_frames_conserved(r);
  }
}

TEST(cubeb, reclock_silence_aware_noise_still_takes_hard_actions)
{
  cubeb_resampler_set_reclock_params(10, 15, -50.0f,
                                     reclock_mode_silence_aware);
  reclock_params_guard guard;
  const double ppms[] = {135.0, -135.0};
  for (double ppm : ppms) {
    reclock_scenario sc = {48000, 48000, 48000, 128,          128,
                           ppm,   false, false, SIGNAL_NOISE, 300.0};
    reclock_result r = reclock_simulate(sc);
    ASSERT_TRUE(r.created);
    EXPECT_TRUE(r.outputs_full);
    EXPECT_GE(r.hard_events, 1) << "ppm " << ppm;
    EXPECT_EQ(r.counters.soft_inserted_frames + r.counters.soft_dropped_frames,
              0)
        << "ppm " << ppm;
    expect_frames_conserved(r);
  }
}

TEST(cubeb, reclock_hard_mode_rate_matches_prediction)
{
  cubeb_resampler_set_reclock_params(10, 15, -50.0f, reclock_mode_hard);
  reclock_params_guard guard;
  const double seconds = 600.0;
  const double ppms[] = {135.0, -135.0};
  for (double ppm : ppms) {
    reclock_scenario sc = {48000, 48000, 48000, 128,          128,
                           ppm,   false, false, SIGNAL_NOISE, seconds};
    reclock_result r = reclock_simulate(sc);
    ASSERT_TRUE(r.created);
    const long observed = r.hard_events;
    const double drift_frames = seconds * 48000.0 * std::fabs(ppm) * 1e-6;
    const double predicted = ppm > 0
                                 ? drift_frames / (r.max_headroom - r.target)
                                 : drift_frames / r.target;
    fprintf(stderr, "reclock hard rate ppm %g: observed %ld predicted %.2f\n",
            ppm, observed, predicted);
    EXPECT_GE(observed, predicted / 2.0) << "ppm " << ppm;
    EXPECT_LE(observed, predicted * 2.0) << "ppm " << ppm;
    expect_frames_conserved(r);
  }
}

TEST(cubeb, reclock_early_input_burst_is_trimmed_during_warmup)
{
  reclock_scenario sc = {48000, 48000, 48000,        512, 512, 0.0,
                         false, false, SIGNAL_NOISE, 4.0, 1.0, 3600};
  reclock_result r = reclock_simulate(sc);
  ASSERT_TRUE(r.created);
  EXPECT_TRUE(r.outputs_full);
  EXPECT_EQ(r.hard_events, 0);
  EXPECT_GE(r.counters.startup_trimmed, 3000);
  EXPECT_LE(std::abs(r.cushion_end - r.target), 512);
  expect_frames_conserved(r);
}

TEST(cubeb, reclock_late_input_burst_causes_one_hard_drop)
{
  cubeb_resampler_set_reclock_params(20, 60, -50.0f, reclock_mode_hard);
  reclock_params_guard guard;
  reclock_scenario sc = {48000, 48000, 48000,        512,  512,  0.0,
                         false, false, SIGNAL_NOISE, 34.0, 30.0, 3600};
  reclock_result r = reclock_simulate(sc);
  ASSERT_TRUE(r.created);
  EXPECT_TRUE(r.outputs_full);
  ASSERT_EQ(r.hard_times.size(), 1u);
  EXPECT_GE(r.hard_times[0], 30.0);
  EXPECT_LE(r.hard_times[0], 32.0);
  EXPECT_EQ(r.counters.hard_drops, 1);
  EXPECT_EQ(r.counters.hard_dropped_frames, 3600);
  long before = 0;
  long after = 0;
  for (const auto & entry : r.target_trace) {
    if (before == 0 && entry.first >= 29.0) {
      before = entry.second;
    }
    if (after == 0 && entry.first >= 31.0) {
      after = entry.second;
    }
  }
  EXPECT_NEAR(before, after, 1);
  expect_frames_conserved(r);
}

TEST(cubeb, reclock_silence_aware_merged_callbacks_do_not_flip_direction)
{
  const double ppms[] = {135.0, -135.0};
  for (double ppm : ppms) {
    reclock_scenario sc = {48000, 48000,         48000, 512,  512, ppm, false,
                           false, SIGNAL_SPEECH, 400.0, -1.0, 0,   7.0};
    reclock_result r = reclock_simulate(sc);
    ASSERT_TRUE(r.created);
    EXPECT_TRUE(r.outputs_full) << "ppm " << ppm;
    EXPECT_EQ(r.hard_events_after_warmup, 0) << "ppm " << ppm;
    const long dropped_after =
        r.counters.soft_dropped_frames - r.warmup_counters.soft_dropped_frames;
    const long inserted_after = r.counters.soft_inserted_frames -
                                r.warmup_counters.soft_inserted_frames;
    fprintf(
        stderr,
        "reclock merged ppm %g: soft dropped %ld inserted %ld after warm-up\n",
        ppm, dropped_after, inserted_after);
    EXPECT_GT(dropped_after + inserted_after, 0) << "ppm " << ppm;
    if (ppm < 0) {
      EXPECT_EQ(dropped_after, 0) << "ppm " << ppm;
    } else {
      EXPECT_EQ(inserted_after, 0) << "ppm " << ppm;
    }
    expect_frames_conserved(r);
  }
}

#undef NOMINMAX
#undef DUMP_ARRAYS
