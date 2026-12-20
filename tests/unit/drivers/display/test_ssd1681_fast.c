/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include <pbl/drivers/display/ssd1681_fast.h>

#include <pbl_test.h>

#define WIDTH       SSD1681_FAST_WIDTH
#define HEIGHT      SSD1681_FAST_HEIGHT
#define ROW_BYTES   SSD1681_FAST_ROW_BYTES
#define FRAME_BYTES SSD1681_FAST_FRAME_BYTES

static struct ssd1681_fast_state s_state;
static uint8_t s_fb[FRAME_BYTES];
static const struct pbl_display_buffer s_buf = {.data = s_fb, .pitch = ROW_BYTES};

static void prv_fill(uint8_t value) {
  memset(s_fb, value, sizeof(s_fb));
}

static void prv_set_pixel(uint16_t x, uint16_t y, bool white) {
  uint8_t *byte = &s_fb[(uint32_t)y * ROW_BYTES + x / 8U];
  uint8_t mask = (uint8_t)(1U << (x % 8U));

  if (white) {
    *byte |= mask;
  } else {
    *byte &= (uint8_t)~mask;
  }
}

static void prv_merge_all(void) {
  (void)ssd1681_fast_merge_rows(&s_state, &s_buf, s_buf.pitch, 0U, HEIGHT - 1U, false);
}

static void prv_scan(void) {
  pbl_test_assert(ssd1681_fast_build_masks(&s_state) > 0U);
  (void)ssd1681_fast_commit_scan(&s_state);
}

PBL_TEST_SETUP(ssd1681_fast) {
  ssd1681_fast_reset(&s_state, 4U);
  prv_fill(0xFFU);
}

PBL_TEST(ssd1681_fast, reset_is_settled_white) {
  pbl_test_assert(!ssd1681_fast_is_active(&s_state));
  pbl_test_assert_eq(ssd1681_fast_build_masks(&s_state), 0U);
  for (uint32_t i = 0U; i < FRAME_BYTES; i++) {
    pbl_test_assert_eq(s_state.target[i], 0xFFU);
  }
}

PBL_TEST(ssd1681_fast, changed_pixel_drives_for_budget) {
  prv_set_pixel(5U, 3U, false);
  prv_merge_all();

  pbl_test_assert(ssd1681_fast_is_active(&s_state));
  pbl_test_assert_eq(ssd1681_fast_build_masks(&s_state), 1U);
  const uint32_t offset = 3U * ROW_BYTES;
  // Class pixel 5 in wire byte 0 is bit 2 after the bit reversal.
  pbl_test_assert_eq(s_state.black_mask[offset], 0x04U);
  pbl_test_assert_eq(s_state.white_mask[offset], 0x00U);

  pbl_test_assert_eq(ssd1681_fast_commit_scan(&s_state), 1U);
  for (uint32_t i = 0U; i < 3U; i++) {
    prv_scan();
  }
  pbl_test_assert(!ssd1681_fast_is_active(&s_state));
  pbl_test_assert_eq(ssd1681_fast_build_masks(&s_state), 0U);
}

PBL_TEST(ssd1681_fast, unchanged_target_continues_budget) {
  prv_set_pixel(10U, 20U, false);
  prv_merge_all();
  pbl_test_assert_eq(ssd1681_fast_build_masks(&s_state), 1U);
  pbl_test_assert_eq(ssd1681_fast_commit_scan(&s_state), 1U);

  // The same frame again must not restart the pixel's budget.
  prv_merge_all();
  pbl_test_assert_eq(ssd1681_fast_build_masks(&s_state), 1U);
  pbl_test_assert_eq(ssd1681_fast_commit_scan(&s_state), 1U);
  prv_scan();
  prv_scan();
  pbl_test_assert(!ssd1681_fast_is_active(&s_state));
}

PBL_TEST(ssd1681_fast, retarget_restarts_budget) {
  prv_set_pixel(0U, 0U, false);
  prv_merge_all();
  prv_scan();
  prv_scan();
  pbl_test_assert_eq(ssd1681_fast_build_masks(&s_state), 1U);
  pbl_test_assert_eq(s_state.black_mask[0], 0x80U);

  prv_set_pixel(0U, 0U, true);
  prv_merge_all();
  pbl_test_assert_eq(ssd1681_fast_build_masks(&s_state), 1U);
  pbl_test_assert_eq(s_state.black_mask[0], 0x00U);
  pbl_test_assert_eq(s_state.white_mask[0], 0x80U);
  pbl_test_assert_eq(ssd1681_fast_commit_scan(&s_state), 1U);
  for (uint32_t i = 0U; i < 3U; i++) {
    prv_scan();
  }
  pbl_test_assert(!ssd1681_fast_is_active(&s_state));
}

PBL_TEST(ssd1681_fast, settled_pixels_are_not_redriven) {
  prv_set_pixel(0U, 0U, false);
  prv_set_pixel(199U, 199U, false);
  prv_merge_all();
  pbl_test_assert_eq(ssd1681_fast_build_masks(&s_state), 2U);

  prv_set_pixel(100U, 100U, false);
  prv_merge_all();
  pbl_test_assert_eq(ssd1681_fast_build_masks(&s_state), 3U);
}

PBL_TEST(ssd1681_fast, settle_clears_pending_budgets) {
  prv_set_pixel(50U, 50U, false);
  prv_merge_all();
  pbl_test_assert(ssd1681_fast_is_active(&s_state));

  ssd1681_fast_settle(&s_state);
  pbl_test_assert(!ssd1681_fast_is_active(&s_state));
  pbl_test_assert_eq(ssd1681_fast_build_masks(&s_state), 0U);
}

PBL_TEST(ssd1681_fast, rotated_rows_land_in_controller_order) {
  prv_set_pixel(5U, 3U, false);

  (void)ssd1681_fast_merge_rows(&s_state, &s_buf, s_buf.pitch, 0U, HEIGHT - 1U, true);
  pbl_test_assert_eq(ssd1681_fast_build_masks(&s_state), 1U);
  const uint32_t offset = (HEIGHT - 1U - 3U) * ROW_BYTES + (ROW_BYTES - 1U);
  pbl_test_assert_eq(s_state.black_mask[offset], 0x20U);
}
