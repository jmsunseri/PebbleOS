/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <pbl/drivers/display.h>

/**
 * @file
 * Per-pixel drive planner for the SSD1681 fast refresh mode.
 *
 * The planner is controller-order (wire order): rows and bits match what the SSD1681 RAM planes
 * expect, so masks can be sent without another conversion. It tracks one target bit and a pulse
 * budget per pixel; unchanged pixels keep their remaining budget and are not driven again. A pixel
 * whose target changes restarts its budget.
 */

#define SSD1681_FAST_WIDTH       200U
#define SSD1681_FAST_HEIGHT      200U
#define SSD1681_FAST_ROW_BYTES   (SSD1681_FAST_WIDTH / 8U)
#define SSD1681_FAST_FRAME_BYTES (SSD1681_FAST_ROW_BYTES * SSD1681_FAST_HEIGHT)
#define SSD1681_FAST_PIXELS      (SSD1681_FAST_WIDTH * SSD1681_FAST_HEIGHT)
#define SSD1681_FAST_MAX_PULSES  15U

/** Per-pixel fast refresh state. */
struct ssd1681_fast_state {
  /** Latest target frame in controller bit order (1 = white). */
  uint8_t target[SSD1681_FAST_FRAME_BYTES];
  /** Remaining pulses per pixel, 4 bits each. */
  uint8_t remaining[SSD1681_FAST_PIXELS / 2U];
  /** Planes built from the current target and remaining budgets. */
  uint8_t black_mask[SSD1681_FAST_FRAME_BYTES];
  uint8_t white_mask[SSD1681_FAST_FRAME_BYTES];
  /** Pulses given to a pixel when its target changes. */
  uint8_t pulse_budget;
};

/** Set the planner to an all-white settled frame. */
void ssd1681_fast_reset(struct ssd1681_fast_state *state, uint8_t pulse_budget);

/**
 * Merge rows @p y0 to @p y1 of a MONO framebuffer into the target frame.
 *
 * @param state Planner state.
 * @param buf Framebuffer, leftmost pixel in the least significant bit.
 * @param pitch Bytes per framebuffer row.
 * @param y0 First row.
 * @param y1 Last row.
 * @param rotated Rotate the image 180 degrees.
 * @return True if any target pixel changed.
 */
bool ssd1681_fast_merge_rows(struct ssd1681_fast_state *state, const struct pbl_display_buffer *buf,
                             uint32_t pitch, uint16_t y0, uint16_t y1, bool rotated);

/**
 * Record that the whole target frame is already shown and needs no more drive.
 */
void ssd1681_fast_settle(struct ssd1681_fast_state *state);

/**
 * Build the disjoint black and white drive masks for the next scan.
 *
 * @param state Planner state.
 * @return Number of pixels to drive in this scan.
 */
uint32_t ssd1681_fast_build_masks(struct ssd1681_fast_state *state);

/**
 * Consume one pulse from every active pixel after a scan was delivered.
 *
 * @param state Planner state.
 * @return Number of pixels still needing drive.
 */
uint32_t ssd1681_fast_commit_scan(struct ssd1681_fast_state *state);

/**
 * Check whether any pixel still has pulses left.
 */
bool ssd1681_fast_is_active(const struct ssd1681_fast_state *state);
