/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include <pbl/drivers/display/ssd1681_fast.h>
#include <pbl/util/bitops.h>

static inline uint8_t prv_remaining(const struct ssd1681_fast_state *state, uint32_t pixel) {
  uint8_t value = state->remaining[pixel >> 1U];

  return (pixel & 1U) != 0U ? (uint8_t)(value >> 4U) : (uint8_t)(value & 0x0FU);
}

static inline void prv_set_remaining(struct ssd1681_fast_state *state, uint32_t pixel,
                                     uint8_t pulses) {
  uint8_t *slot = &state->remaining[pixel >> 1U];

  if ((pixel & 1U) != 0U) {
    *slot = (uint8_t)((*slot & 0x0FU) | (pulses << 4U));
  } else {
    *slot = (uint8_t)((*slot & 0xF0U) | (pulses & 0x0FU));
  }
}

void ssd1681_fast_reset(struct ssd1681_fast_state *state, uint8_t pulse_budget) {
  memset(state, 0, sizeof(*state));
  memset(state->target, 0xFF, sizeof(state->target));
  state->pulse_budget = pulse_budget;
}

void ssd1681_fast_settle(struct ssd1681_fast_state *state) {
  memset(state->remaining, 0, sizeof(state->remaining));
  memset(state->black_mask, 0, sizeof(state->black_mask));
  memset(state->white_mask, 0, sizeof(state->white_mask));
}

bool ssd1681_fast_merge_rows(struct ssd1681_fast_state *state, const struct pbl_display_buffer *buf,
                             uint32_t pitch, uint16_t y0, uint16_t y1, bool rotated) {
  bool any_changed = false;

  for (uint16_t y = y0; y <= y1; y++) {
    const uint16_t src_y = rotated ? (SSD1681_FAST_HEIGHT - 1U - y) : y;
    const uint8_t *src = &buf->data[src_y * pitch];
    uint8_t *target = &state->target[y * SSD1681_FAST_ROW_BYTES];

    for (uint16_t i = 0U; i < SSD1681_FAST_ROW_BYTES; i++) {
      uint8_t wire;
      if (rotated) {
        wire = src[SSD1681_FAST_ROW_BYTES - 1U - i];
      } else {
        wire = pbl_bitrev8(src[i]);
      }

      uint8_t changed = wire ^ target[i];
      target[i] = wire;
      if (changed != 0U) {
        any_changed = true;
      }
      while (changed != 0U) {
        uint8_t bit = (uint8_t)__builtin_ctz(changed);
        uint32_t pixel = (uint32_t)y * SSD1681_FAST_WIDTH + (uint32_t)i * 8U + bit;
        prv_set_remaining(state, pixel, state->pulse_budget);
        changed &= (uint8_t)(changed - 1U);
      }
    }
  }

  return any_changed;
}

uint32_t ssd1681_fast_build_masks(struct ssd1681_fast_state *state) {
  uint32_t driven = 0U;

  for (uint16_t y = 0U; y < SSD1681_FAST_HEIGHT; y++) {
    for (uint16_t i = 0U; i < SSD1681_FAST_ROW_BYTES; i++) {
      const uint32_t offset = (uint32_t)y * SSD1681_FAST_ROW_BYTES + i;
      const uint8_t target = state->target[offset];
      uint8_t black = 0U;
      uint8_t white = 0U;

      for (uint8_t bit = 0U; bit < 8U; bit++) {
        uint32_t pixel = (uint32_t)y * SSD1681_FAST_WIDTH + (uint32_t)i * 8U + bit;
        if (prv_remaining(state, pixel) == 0U) {
          continue;
        }

        const uint8_t mask = (uint8_t)(1U << bit);
        if ((target & mask) != 0U) {
          white |= mask;
        } else {
          black |= mask;
        }
        driven++;
      }

      state->black_mask[offset] = black;
      state->white_mask[offset] = white;
    }
  }

  return driven;
}

uint32_t ssd1681_fast_commit_scan(struct ssd1681_fast_state *state) {
  uint32_t active = 0U;

  for (uint32_t pixel = 0U; pixel < SSD1681_FAST_PIXELS; pixel++) {
    uint8_t pulses = prv_remaining(state, pixel);
    if (pulses == 0U) {
      continue;
    }

    pulses--;
    prv_set_remaining(state, pixel, pulses);
    if (pulses != 0U) {
      active++;
    }
  }

  return active;
}

bool ssd1681_fast_is_active(const struct ssd1681_fast_state *state) {
  for (uint32_t i = 0U; i < sizeof(state->remaining); i++) {
    if (state->remaining[i] != 0U) {
      return true;
    }
  }

  return false;
}
