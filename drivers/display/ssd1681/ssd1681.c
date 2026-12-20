/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <string.h>

#include <pbl/devicetree.h>
#include <pbl/drivers/display/ssd1681.h>
#include <pbl/kernel/delay.h>
#include <pbl/kernel/irq.h>
#include <pbl/logging/logging.h>
#include <pbl/util/bitops.h>
#include <pbl/util/misc.h>

#ifdef CONFIG_DISPLAY_SSD1681_FAST_REFRESH
#include "ssd1681_waveforms.h"
#endif

PBL_LOG_MODULE_DECLARE(driver_display, CONFIG_DRIVER_DISPLAY_LOG_LEVEL);

#define CMD_DRIVER_OUTPUT_CONTROL 0x01U
#define CMD_GATE_VOLTAGE          0x03U
#define CMD_SOURCE_VOLTAGE        0x04U
#define CMD_DEEP_SLEEP            0x10U
#define CMD_DATA_ENTRY_MODE       0x11U
#define CMD_SW_RESET              0x12U
#define CMD_TEMP_SENSOR_CONTROL   0x18U
#define CMD_MASTER_ACTIVATION     0x20U
#define CMD_DISPLAY_UPDATE_CTRL_1 0x21U
#define CMD_DISPLAY_UPDATE_CTRL_2 0x22U
#define CMD_WRITE_RAM             0x24U
#define CMD_WRITE_RAM_OLD         0x26U
#define CMD_VCOM                  0x2CU
// Command 0x30 programs waveform OTP and is deliberately never used. LUTs are volatile via 0x32.
#define CMD_WRITE_LUT       0x32U
#define CMD_PARTIAL_DISPLAY 0x37U
#define CMD_BORDER_WAVEFORM 0x3CU
#define CMD_END_OPTION      0x3FU
#define CMD_RAM_X_START_END 0x44U
#define CMD_RAM_Y_START_END 0x45U
#define CMD_RAM_X_COUNTER   0x4EU
#define CMD_RAM_Y_COUNTER   0x4FU

#define RESET_LOW_MS         10U
#define FAST_RESET_LOW_MS    20U
#define FAST_RESET_SETTLE_MS 50U
#define RESET_SETTLE_MS      10U
#define BUSY_POLL_US         1000U
#define BUSY_TIMEOUT_MS      5000U
#define FAST_FRAME_RATE_CODE 2U

static const struct pbl_display_ssd1681 *prv_ssd(const struct pbl_display *disp) {
  return PBL_CONTAINER_OF(disp, struct pbl_display_ssd1681, disp);
}

static int prv_wait_busy(const struct pbl_display_ssd1681 *ssd) {
  for (uint32_t ms = 0U; ms < BUSY_TIMEOUT_MS; ms++) {
    if (pbl_gpio_get(&ssd->busy) == 0) {
      return 0;
    }
    pbl_busy_wait_us(BUSY_POLL_US);
  }

  return -ETIMEDOUT;
}

static int prv_cmd_locked(const struct pbl_display_ssd1681 *ssd, uint8_t cmd, const uint8_t *data,
                          size_t len) {
  int ret;

  (void)pbl_gpio_set(&ssd->dc, false);
  ret = pbl_spi_write(&ssd->spi, &cmd, 1U);
  if (ret != 0 || len == 0U) {
    return ret;
  }

  (void)pbl_gpio_set(&ssd->dc, true);
  return pbl_spi_write(&ssd->spi, data, (uint32_t)len);
}

static int prv_cmd(const struct pbl_display_ssd1681 *ssd, uint8_t cmd, const uint8_t *data,
                   size_t len) {
  int ret;

  ret = pbl_spi_hold(&ssd->spi);
  if (ret != 0) {
    return ret;
  }

  ret = prv_cmd_locked(ssd, cmd, data, len);
  pbl_spi_release(&ssd->spi);

  return ret;
}

static int prv_cmd1(const struct pbl_display_ssd1681 *ssd, uint8_t cmd, uint8_t data) {
  return prv_cmd(ssd, cmd, &data, 1U);
}

// Sends the addressed rows to one RAM plane, converting MONO rows to controller bit order
static int prv_write_plane(const struct pbl_display_ssd1681 *ssd, uint8_t cmd,
                           const struct pbl_display_buffer *buf, uint16_t y0, uint16_t y1) {
  const struct pbl_display_ssd1681_state *state = ssd->state;
  uint8_t row[SSD1681_WIDTH_BYTES];
  int ret;

  ret = pbl_spi_hold(&ssd->spi);
  if (ret != 0) {
    return ret;
  }

  ret = prv_cmd_locked(ssd, cmd, nullptr, 0U);
  if (ret != 0) {
    goto out;
  }

  (void)pbl_gpio_set(&ssd->dc, true);

  for (uint16_t y = y0; y <= y1; y++) {
    uint16_t src_y = state->rotated ? (SSD1681_HEIGHT - 1U - y) : y;
    const uint8_t *src = &buf->data[src_y * buf->pitch];

    if (state->rotated) {
      for (uint16_t i = 0U; i < SSD1681_WIDTH_BYTES; i++) {
        row[i] = src[SSD1681_WIDTH_BYTES - 1U - i];
      }
    } else {
      for (uint16_t i = 0U; i < SSD1681_WIDTH_BYTES; i++) {
        row[i] = pbl_bitrev8(src[i]);
      }
    }

    ret = pbl_spi_write(&ssd->spi, row, SSD1681_WIDTH_BYTES);
    if (ret != 0) {
      goto out;
    }
  }

out:
  pbl_spi_release(&ssd->spi);

  return ret;
}

static int prv_write_plane_white(const struct pbl_display_ssd1681 *ssd, uint8_t cmd, uint16_t y0,
                                 uint16_t y1) {
  static const uint8_t white[SSD1681_WIDTH_BYTES] = {
    [0 ... SSD1681_WIDTH_BYTES - 1U] = 0xFFU,
  };
  int ret;

  ret = pbl_spi_hold(&ssd->spi);
  if (ret != 0) {
    return ret;
  }

  ret = prv_cmd_locked(ssd, cmd, nullptr, 0U);
  if (ret != 0) {
    goto out;
  }

  (void)pbl_gpio_set(&ssd->dc, true);

  for (uint16_t y = y0; y <= y1; y++) {
    ret = pbl_spi_write(&ssd->spi, white, sizeof(white));
    if (ret != 0) {
      goto out;
    }
  }

out:
  pbl_spi_release(&ssd->spi);

  return ret;
}

static int prv_set_window(const struct pbl_display_ssd1681 *ssd, uint16_t y0, uint16_t y1) {
  const uint8_t x_data[] = {0x00U, (uint8_t)(SSD1681_WIDTH_BYTES - 1U)};
  const uint8_t y_data[] = {
    (uint8_t)(y0 & 0xFFU), (uint8_t)(y0 >> 8), (uint8_t)(y1 & 0xFFU), (uint8_t)(y1 >> 8)
  };
  const uint8_t x_counter[] = {0x00U};
  const uint8_t y_counter[] = {(uint8_t)(y0 & 0xFFU), (uint8_t)(y0 >> 8)};
  int ret;

  ret = prv_cmd(ssd, CMD_RAM_X_START_END, x_data, sizeof(x_data));
  if (ret != 0) {
    return ret;
  }
  ret = prv_cmd(ssd, CMD_RAM_Y_START_END, y_data, sizeof(y_data));
  if (ret != 0) {
    return ret;
  }
  ret = prv_cmd(ssd, CMD_RAM_X_COUNTER, x_counter, sizeof(x_counter));
  if (ret != 0) {
    return ret;
  }

  return prv_cmd(ssd, CMD_RAM_Y_COUNTER, y_counter, sizeof(y_counter));
}

static int prv_activate(const struct pbl_display_ssd1681 *ssd, uint8_t control) {
  int ret;

  ret = prv_cmd1(ssd, CMD_DISPLAY_UPDATE_CTRL_2, control);
  if (ret != 0) {
    return ret;
  }

  ret = prv_cmd(ssd, CMD_MASTER_ACTIVATION, nullptr, 0U);
  if (ret != 0) {
    return ret;
  }

  return prv_wait_busy(ssd);
}

static int prv_refresh(const struct pbl_display_ssd1681 *ssd) {
  // OTP waveform full refresh: enable clock/analog, display, then disable analog/clock
  return prv_activate(ssd, 0xF7U);
}

#ifdef CONFIG_DISPLAY_SSD1681_FAST_REFRESH
static int prv_write_wire_plane(const struct pbl_display_ssd1681 *ssd, uint8_t cmd,
                                const uint8_t *data) {
  int ret;

  ret = pbl_spi_hold(&ssd->spi);
  if (ret != 0) {
    return ret;
  }

  ret = prv_cmd_locked(ssd, cmd, nullptr, 0U);
  if (ret == 0) {
    (void)pbl_gpio_set(&ssd->dc, true);
    ret = pbl_spi_write(&ssd->spi, data, SSD1681_FAST_FRAME_BYTES);
  }

  pbl_spi_release(&ssd->spi);

  return ret;
}
#endif

static int prv_reset(const struct pbl_display_ssd1681 *ssd) {
  int ret;

  (void)pbl_gpio_set(&ssd->reset, true);
  pbl_busy_wait_us(RESET_LOW_MS * 1000U);
  (void)pbl_gpio_set(&ssd->reset, false);
  pbl_busy_wait_us(RESET_SETTLE_MS * 1000U);

  ret = prv_wait_busy(ssd);
  if (ret != 0) {
    return ret;
  }

  // Software reset, then wait until the controller is idle
  ret = prv_cmd(ssd, CMD_SW_RESET, nullptr, 0U);
  if (ret != 0) {
    return ret;
  }

  pbl_busy_wait_us(RESET_SETTLE_MS * 1000U);

  return prv_wait_busy(ssd);
}

// Sequence template for the GD/SSD1681; confirm LUT and VCOM/voltage values against the FL04
// module datasheet before hardware bring-up.
static int prv_hw_init(const struct pbl_display_ssd1681 *ssd) {
  static const uint8_t driver_output[] = {0xC7U, 0x00U, 0x00U};
  static const uint8_t ram_x[] = {0x00U, (uint8_t)(SSD1681_WIDTH_BYTES - 1U)};
  static const uint8_t ram_y[] = {0x00U, 0x00U, 0xC7U, 0x00U};
  static const uint8_t update_ctrl1[] = {0x00U, 0x80U};
  static const uint8_t y_counter[] = {0x00U, 0x00U};
  int ret;

  ret = prv_reset(ssd);
  if (ret != 0) {
    return ret;
  }

  ret = prv_cmd(ssd, CMD_DRIVER_OUTPUT_CONTROL, driver_output, sizeof(driver_output));
  if (ret != 0) {
    return ret;
  }

  ret = prv_cmd1(ssd, CMD_DATA_ENTRY_MODE, 0x03U);
  if (ret != 0) {
    return ret;
  }

  ret = prv_cmd(ssd, CMD_RAM_X_START_END, ram_x, sizeof(ram_x));
  if (ret != 0) {
    return ret;
  }

  ret = prv_cmd(ssd, CMD_RAM_Y_START_END, ram_y, sizeof(ram_y));
  if (ret != 0) {
    return ret;
  }

  ret = prv_cmd1(ssd, CMD_RAM_X_COUNTER, 0x00U);
  if (ret != 0) {
    return ret;
  }

  ret = prv_cmd(ssd, CMD_RAM_Y_COUNTER, y_counter, sizeof(y_counter));
  if (ret != 0) {
    return ret;
  }

  ret = prv_cmd1(ssd, CMD_BORDER_WAVEFORM, 0x05U);
  if (ret != 0) {
    return ret;
  }

  ret = prv_cmd(ssd, CMD_DISPLAY_UPDATE_CTRL_1, update_ctrl1, sizeof(update_ctrl1));
  if (ret != 0) {
    return ret;
  }

  ret = prv_cmd1(ssd, CMD_TEMP_SENSOR_CONTROL, 0x80U);
  if (ret != 0) {
    return ret;
  }

  return 0;
}

static int prv_panel_clear(const struct pbl_display_ssd1681 *ssd) {
  int ret;

  ret = prv_set_window(ssd, 0U, SSD1681_HEIGHT - 1U);
  if (ret != 0) {
    return ret;
  }

  ret = prv_write_plane_white(ssd, CMD_WRITE_RAM, 0U, SSD1681_HEIGHT - 1U);
  if (ret != 0) {
    return ret;
  }

  ret = prv_write_plane_white(ssd, CMD_WRITE_RAM_OLD, 0U, SSD1681_HEIGHT - 1U);
  if (ret != 0) {
    return ret;
  }

  return prv_refresh(ssd);
}

#ifdef CONFIG_DISPLAY_SSD1681_FAST_REFRESH
#if CONFIG_DISPLAY_SSD1681_FAST_SCAN_GAP_MS > 0
#define FAST_SCAN_DELAY PBL_MSEC(CONFIG_DISPLAY_SSD1681_FAST_SCAN_GAP_MS)
#else
#define FAST_SCAN_DELAY PBL_NO_WAIT
#endif

static const struct pbl_display_ssd1681 *prv_fast_ssd(
    const struct pbl_display_ssd1681_state *state) {
  return PBL_CONTAINER_OF(state->owner, struct pbl_display_ssd1681, disp);
}

static int prv_fast_reset_hw(const struct pbl_display_ssd1681 *ssd) {
  (void)pbl_gpio_set(&ssd->reset, true);
  pbl_busy_wait_us(FAST_RESET_SETTLE_MS * 1000U);
  (void)pbl_gpio_set(&ssd->reset, false);
  pbl_busy_wait_us(FAST_RESET_LOW_MS * 1000U);
  (void)pbl_gpio_set(&ssd->reset, true);
  pbl_busy_wait_us(FAST_RESET_SETTLE_MS * 1000U);

  return prv_wait_busy(ssd);
}

static int prv_fast_setup_registers(const struct pbl_display_ssd1681 *ssd, uint8_t border) {
  static const uint8_t driver_output[] = {0xC7U, 0x00U, 0x00U};
  int ret;

  ret = prv_cmd(ssd, CMD_DRIVER_OUTPUT_CONTROL, driver_output, sizeof(driver_output));
  if (ret != 0) {
    return ret;
  }

  ret = prv_cmd1(ssd, CMD_DATA_ENTRY_MODE, 0x03U);
  if (ret != 0) {
    return ret;
  }

  ret = prv_cmd1(ssd, CMD_TEMP_SENSOR_CONTROL, 0x80U);
  if (ret != 0) {
    return ret;
  }

  ret = prv_set_window(ssd, 0U, SSD1681_HEIGHT - 1U);
  if (ret != 0) {
    return ret;
  }

  return prv_cmd1(ssd, CMD_BORDER_WAVEFORM, border);
}

static int prv_fast_load_package(const struct pbl_display_ssd1681 *ssd, const uint8_t *package,
                                 bool mixed) {
  uint8_t lut[SSD1681_LUT_BYTES];
  const uint8_t *source = package;
  int ret;

  if (mixed) {
    memcpy(lut, package, sizeof(lut));
    // Single-frame mixed waveform: zero the unused rows and the trailing hold frame.
    lut[1] = 0U;
    lut[37] = 0U;
    lut[60] = 0U;
    lut[68] = 0U;
    lut[144] = (uint8_t)((lut[144] & 0xF8U) | FAST_FRAME_RATE_CODE);
    source = lut;
  }

  ret = prv_cmd(ssd, CMD_WRITE_LUT, source, SSD1681_LUT_BYTES);
  if (ret != 0) {
    return ret;
  }
  ret = prv_wait_busy(ssd);
  if (ret != 0) {
    return ret;
  }

  ret = prv_cmd1(ssd, CMD_END_OPTION, package[SSD1681_WAVEFORM_END]);
  if (ret != 0) {
    return ret;
  }
  ret = prv_cmd1(ssd, CMD_GATE_VOLTAGE, package[SSD1681_WAVEFORM_GATE]);
  if (ret != 0) {
    return ret;
  }
  ret = prv_cmd(ssd, CMD_SOURCE_VOLTAGE, &package[SSD1681_WAVEFORM_SOURCE], 3U);
  if (ret != 0) {
    return ret;
  }

  return prv_cmd1(ssd, CMD_VCOM, package[SSD1681_WAVEFORM_VCOM]);
}

static int prv_fast_power_off_analog(const struct pbl_display_ssd1681 *ssd) {
  struct pbl_display_ssd1681_state *state = ssd->state;
  int ret;

  if (!state->fast_analog_on) {
    return 0;
  }

  ret = prv_activate(ssd, 0x03U);
  if (ret == 0) {
    state->fast_analog_on = false;
  }

  return ret;
}

// Full clean refresh of the planner target using the volatile full waveform package.
static int prv_fast_full_clean(const struct pbl_display_ssd1681 *ssd) {
  struct pbl_display_ssd1681_state *state = ssd->state;
  int ret;

  ret = prv_fast_power_off_analog(ssd);
  if (ret != 0) {
    return ret;
  }

  ret = prv_fast_reset_hw(ssd);
  if (ret != 0) {
    return ret;
  }

  ret = prv_fast_setup_registers(ssd, 0x01U);
  if (ret != 0) {
    return ret;
  }

  // Load temperature compensation before writing the waveform package.
  ret = prv_activate(ssd, 0xB1U);
  if (ret != 0) {
    return ret;
  }

  ret = prv_fast_load_package(ssd, ssd1681_waveform_full, false);
  if (ret != 0) {
    return ret;
  }

  ret = prv_write_wire_plane(ssd, CMD_WRITE_RAM, state->fast.target);
  if (ret != 0) {
    return ret;
  }
  ret = prv_write_wire_plane(ssd, CMD_WRITE_RAM_OLD, state->fast.target);
  if (ret != 0) {
    return ret;
  }

  ret = prv_activate(ssd, 0xC7U);
  if (ret != 0) {
    return ret;
  }

  state->fast_partial_prepared = false;
  state->fast_analog_on = false;
  state->fast_clean_needed = false;
  state->fast_ending_pending = false;
  state->fast_fault = false;
  state->fast_scans_since_clean = 0U;
  ssd1681_fast_settle(&state->fast);

  return 0;
}

// Prepare the mixed partial session once after a clean; the LUT and analog supply persist.
static int prv_fast_prepare_partial(const struct pbl_display_ssd1681 *ssd) {
  static const uint8_t partial_config[10] = {0};
  struct pbl_display_ssd1681_state *state = ssd->state;
  int ret;

  ret = prv_fast_reset_hw(ssd);
  if (ret != 0) {
    return ret;
  }

  ret = prv_fast_setup_registers(ssd, 0x80U);
  if (ret != 0) {
    return ret;
  }

  ret = prv_fast_load_package(ssd, ssd1681_waveform_partial, true);
  if (ret != 0) {
    return ret;
  }

  // Disable automatic RAM ping-pong: each scan supplies both mask planes.
  ret = prv_cmd(ssd, CMD_PARTIAL_DISPLAY, partial_config, sizeof(partial_config));
  if (ret != 0) {
    return ret;
  }

  ret = prv_cmd1(ssd, CMD_BORDER_WAVEFORM, 0x80U);
  if (ret != 0) {
    return ret;
  }

  ret = prv_activate(ssd, 0xC0U);
  if (ret != 0) {
    return ret;
  }

  state->fast_partial_prepared = true;
  state->fast_analog_on = true;

  return 0;
}

static int prv_fast_mixed_scan(const struct pbl_display_ssd1681 *ssd, const uint8_t *black,
                               const uint8_t *white) {
  struct pbl_display_ssd1681_state *state = ssd->state;
  int ret;

  if (!state->fast_partial_prepared) {
    ret = prv_fast_prepare_partial(ssd);
    if (ret != 0) {
      return ret;
    }
  } else if (!state->fast_analog_on) {
    ret = prv_activate(ssd, 0xC0U);
    if (ret != 0) {
      return ret;
    }
    state->fast_analog_on = true;
  }

  ret = prv_set_window(ssd, 0U, SSD1681_HEIGHT - 1U);
  if (ret != 0) {
    return ret;
  }

  // (R, BW) = 00 hold, 10 drive black, 01 drive white.
  ret = prv_write_wire_plane(ssd, CMD_WRITE_RAM_OLD, black);
  if (ret != 0) {
    return ret;
  }
  ret = prv_write_wire_plane(ssd, CMD_WRITE_RAM, white);
  if (ret != 0) {
    return ret;
  }

  return prv_activate(ssd, 0x0CU);
}

static void prv_fast_fault(struct pbl_display_ssd1681_state *state, const char *where, int err) {
  PBL_LOG_ERR("SSD1681 fast refresh %s failed: %d", where, err);
  state->fast_fault = true;
  state->fast_clean_needed = true;
  state->fast_ending_pending = false;
  (void)prv_fast_power_off_analog(prv_fast_ssd(state));
}

static void prv_fast_work(struct pbl_work *work) {
  struct pbl_delayed_work *dwork = PBL_CONTAINER_OF(work, struct pbl_delayed_work, work);
  struct pbl_display_ssd1681_state *state =
      PBL_CONTAINER_OF(dwork, struct pbl_display_ssd1681_state, fast_work);
  const struct pbl_display_ssd1681 *ssd = prv_fast_ssd(state);
  int ret;

  ret = pbl_mutex_lock(&state->fast_lock, PBL_FOREVER);
  if (ret != 0) {
    return;
  }

  if (!state->fast_enabled || !state->enabled || state->fast_fault) {
    pbl_mutex_unlock(&state->fast_lock);
    return;
  }

  if (state->fast_clean_needed) {
    ret = prv_fast_full_clean(ssd);
    if (ret != 0) {
      prv_fast_fault(state, "clean", ret);
    }
    pbl_mutex_unlock(&state->fast_lock);
    return;
  }

  const uint32_t driven = ssd1681_fast_build_masks(&state->fast);
  if (driven == 0U) {
    if (state->fast_ending_pending) {
      ret = prv_fast_mixed_scan(ssd, state->fast.black_mask, state->fast.white_mask);
      if (ret == 0) {
        state->fast_ending_pending = false;
        ret = prv_fast_power_off_analog(ssd);
      }
      if (ret != 0) {
        prv_fast_fault(state, "hold ending", ret);
      }
    } else if (state->fast_analog_on) {
      ret = prv_fast_power_off_analog(ssd);
      if (ret != 0) {
        prv_fast_fault(state, "power off", ret);
      }
    }
    pbl_mutex_unlock(&state->fast_lock);
    return;
  }

  ret = prv_fast_mixed_scan(ssd, state->fast.black_mask, state->fast.white_mask);
  if (ret != 0) {
    prv_fast_fault(state, "scan", ret);
    pbl_mutex_unlock(&state->fast_lock);
    return;
  }

  const uint32_t active = ssd1681_fast_commit_scan(&state->fast);
  state->fast_scans_since_clean++;

  if (state->fast_scans_since_clean >= CONFIG_DISPLAY_SSD1681_FAST_CLEAN_INTERVAL) {
    state->fast_clean_needed = true;
    state->fast_ending_pending = false;
    pbl_delayed_work_reschedule(&pbl_sys_workq, &state->fast_work, PBL_NO_WAIT);
  } else if (active != 0U) {
    pbl_delayed_work_reschedule(&pbl_sys_workq, &state->fast_work, FAST_SCAN_DELAY);
  } else {
    state->fast_ending_pending = true;
    pbl_delayed_work_reschedule(&pbl_sys_workq, &state->fast_work, PBL_NO_WAIT);
  }

  pbl_mutex_unlock(&state->fast_lock);
}

static int prv_fast_update(const struct pbl_display *disp, const struct pbl_display_buffer *buf,
                           uint16_t y0, uint16_t y1) {
  const struct pbl_display_ssd1681 *ssd = prv_ssd(disp);
  struct pbl_display_ssd1681_state *state = ssd->state;
  int ret;

  ret = pbl_mutex_lock(&state->fast_lock, PBL_FOREVER);
  if (ret != 0) {
    return ret;
  }

  if (!state->fast_enabled || !state->enabled) {
    pbl_mutex_unlock(&state->fast_lock);
    return -ENODEV;
  }

  if (state->fast_fault) {
    state->fast_fault = false;
    state->fast_clean_needed = true;
  }

  const bool changed =
      ssd1681_fast_merge_rows(&state->fast, buf, buf->pitch, y0, y1, state->rotated);
  if (changed) {
    state->fast_ending_pending = false;
  }

  if (changed || state->fast_clean_needed || ssd1681_fast_is_active(&state->fast)) {
    // A new frame replaces any pending scan gap; stale frames are never queued.
    pbl_delayed_work_reschedule(&pbl_sys_workq, &state->fast_work, PBL_NO_WAIT);
  }

  pbl_mutex_unlock(&state->fast_lock);

  // The driver owns the latest target from here; the next update may retarget at any scan.
  pbl_display_complete(disp, 0);

  return 0;
}

static void prv_fast_track_stock_rows(const struct pbl_display_ssd1681 *ssd,
                                      const struct pbl_display_buffer *buf, uint16_t y0,
                                      uint16_t y1) {
  struct pbl_display_ssd1681_state *state = ssd->state;

  if (pbl_mutex_lock(&state->fast_lock, PBL_FOREVER) != 0) {
    return;
  }
  (void)ssd1681_fast_merge_rows(&state->fast, buf, buf->pitch, y0, y1, state->rotated);
  ssd1681_fast_settle(&state->fast);
  pbl_mutex_unlock(&state->fast_lock);
}
#endif

static int prv_init(const struct pbl_display *disp) {
  const struct pbl_display_ssd1681 *ssd = prv_ssd(disp);
  struct pbl_display_ssd1681_state *state = ssd->state;
  int ret;

  *state = (struct pbl_display_ssd1681_state){.owner = disp};
#ifdef CONFIG_DISPLAY_SSD1681_FAST_REFRESH
  pbl_mutex_init(&state->fast_lock);
  pbl_delayed_work_init(&state->fast_work, prv_fast_work);
  ssd1681_fast_reset(&state->fast, CONFIG_DISPLAY_SSD1681_FAST_PULSES);
#endif

  ret = pbl_spi_setup(&ssd->spi);
  if (ret != 0) {
    return ret;
  }

  ret = pbl_gpio_configure(&ssd->dc, PBL_GPIO_OUTPUT_INACTIVE);
  if (ret != 0) {
    return ret;
  }

  ret = pbl_gpio_configure(&ssd->reset, PBL_GPIO_OUTPUT_INACTIVE);
  if (ret != 0) {
    return ret;
  }

  ret = pbl_gpio_configure(&ssd->busy, PBL_GPIO_INPUT);
  if (ret != 0) {
    return ret;
  }

  ret = prv_hw_init(ssd);
  if (ret != 0) {
    return ret;
  }

  state->enabled = true;

  return prv_panel_clear(ssd);
}

static int prv_enable(const struct pbl_display *disp) {
  const struct pbl_display_ssd1681 *ssd = prv_ssd(disp);
  struct pbl_display_ssd1681_state *state = ssd->state;
  int ret;

  if (state->enabled) {
    return 0;
  }

  ret = prv_hw_init(ssd);
  if (ret == 0) {
    state->enabled = true;
#ifdef CONFIG_DISPLAY_SSD1681_FAST_REFRESH
    state->fast_partial_prepared = false;
    state->fast_analog_on = false;
    state->fast_ending_pending = false;
    state->fast_fault = false;
    if (state->fast_enabled) {
      state->fast_clean_needed = true;
    }
#endif
  }

  return ret;
}

static int prv_disable(const struct pbl_display *disp) {
  const struct pbl_display_ssd1681 *ssd = prv_ssd(disp);
  struct pbl_display_ssd1681_state *state = ssd->state;
  int ret = 0;

  if (!state->enabled) {
    return 0;
  }

#ifdef CONFIG_DISPLAY_SSD1681_FAST_REFRESH
  pbl_delayed_work_cancel_sync(&state->fast_work);
  (void)pbl_mutex_lock(&state->fast_lock, PBL_FOREVER);
  if (state->fast_analog_on) {
    ret = prv_activate(ssd, 0x03U);
    state->fast_analog_on = false;
  }
  state->fast_partial_prepared = false;
  state->fast_ending_pending = false;
  if (state->fast_enabled) {
    state->fast_clean_needed = true;
  }
#endif
  state->enabled = false;

  // Deep sleep mode 1
  if (ret == 0) {
    ret = prv_cmd1(ssd, CMD_DEEP_SLEEP, 0x01U);
  }

#ifdef CONFIG_DISPLAY_SSD1681_FAST_REFRESH
  pbl_mutex_unlock(&state->fast_lock);
#endif

  return ret;
}

static int prv_set_rotated(const struct pbl_display *disp, bool rotated) {
  struct pbl_display_ssd1681_state *state = prv_ssd(disp)->state;

  state->rotated = rotated;

  return 0;
}

static int prv_update(const struct pbl_display *disp, const struct pbl_display_buffer *buf,
                      uint16_t y0, uint16_t y1) {
  const struct pbl_display_ssd1681 *ssd = prv_ssd(disp);
  int ret;

  if (!ssd->state->enabled) {
    return -ENODEV;
  }

#ifdef CONFIG_DISPLAY_SSD1681_FAST_REFRESH
  bool fast_enabled;
  (void)pbl_mutex_lock(&ssd->state->fast_lock, PBL_FOREVER);
  fast_enabled = ssd->state->fast_enabled;
  pbl_mutex_unlock(&ssd->state->fast_lock);
  if (fast_enabled) {
    return prv_fast_update(disp, buf, y0, y1);
  }
#endif

  ret = prv_set_window(ssd, y0, y1);
  if (ret != 0) {
    return ret;
  }

  // OTP full refresh compares the new and old planes; write both so the addressed rows are the
  // image the controller refreshes to.
  ret = prv_write_plane(ssd, CMD_WRITE_RAM, buf, y0, y1);
  if (ret != 0) {
    return ret;
  }

  ret = prv_write_plane(ssd, CMD_WRITE_RAM_OLD, buf, y0, y1);
  if (ret != 0) {
    return ret;
  }

  ret = prv_refresh(ssd);
  if (ret != 0) {
    return ret;
  }

#ifdef CONFIG_DISPLAY_SSD1681_FAST_REFRESH
  // Keep the planner target in step with the stock image so fast mode can start cleanly.
  prv_fast_track_stock_rows(ssd, buf, y0, y1);
#endif

  pbl_display_complete(disp, 0);

  return 0;
}

static int prv_clear(const struct pbl_display *disp) {
  const struct pbl_display_ssd1681 *ssd = prv_ssd(disp);
  struct pbl_display_ssd1681_state *state = ssd->state;
  int ret;

  if (!state->enabled) {
    return -ENODEV;
  }

#ifdef CONFIG_DISPLAY_SSD1681_FAST_REFRESH
  if (state->fast_enabled) {
    pbl_delayed_work_cancel_sync(&state->fast_work);
    (void)pbl_mutex_lock(&state->fast_lock, PBL_FOREVER);
    ssd1681_fast_reset(&state->fast, CONFIG_DISPLAY_SSD1681_FAST_PULSES);
    ret = prv_fast_full_clean(ssd);
    if (ret != 0) {
      prv_fast_fault(state, "clear", ret);
    }
    pbl_mutex_unlock(&state->fast_lock);
    return ret;
  }
#endif

  ret = prv_panel_clear(ssd);
#ifdef CONFIG_DISPLAY_SSD1681_FAST_REFRESH
  if (ret == 0) {
    (void)pbl_mutex_lock(&state->fast_lock, PBL_FOREVER);
    ssd1681_fast_reset(&state->fast, CONFIG_DISPLAY_SSD1681_FAST_PULSES);
    pbl_mutex_unlock(&state->fast_lock);
  }
#endif
  return ret;
}

#ifdef CONFIG_DISPLAY_SSD1681_FAST_REFRESH
int pbl_display_ssd1681_set_fast_refresh(const struct pbl_display *disp, bool enabled) {
  if (disp->ops != &pbl_display_ssd1681_ops) {
    return -ENOTSUP;
  }

  const struct pbl_display_ssd1681 *ssd = prv_ssd(disp);
  struct pbl_display_ssd1681_state *state = ssd->state;
  int ret = 0;

  if (!state->enabled) {
    return -ENODEV;
  }

  pbl_delayed_work_cancel_sync(&state->fast_work);
  (void)pbl_mutex_lock(&state->fast_lock, PBL_FOREVER);

  if (enabled) {
    if (!state->fast_enabled) {
      state->fast_enabled = true;
      state->fast_partial_prepared = false;
      state->fast_analog_on = false;
      state->fast_ending_pending = false;
      state->fast_fault = false;
      state->fast_clean_needed = true;
      state->fast_scans_since_clean = 0U;
      state->fast.pulse_budget = CONFIG_DISPLAY_SSD1681_FAST_PULSES;
      ssd1681_fast_settle(&state->fast);
      pbl_delayed_work_reschedule(&pbl_sys_workq, &state->fast_work, PBL_NO_WAIT);
    }
  } else if (state->fast_enabled) {
    // One full clean of the last image, then restore the stock controller configuration.
    ret = prv_fast_full_clean(ssd);
    if (ret == 0) {
      ret = prv_hw_init(ssd);
    }
    if (ret == 0) {
      state->fast_enabled = false;
      state->fast_clean_needed = false;
      ssd1681_fast_settle(&state->fast);
    } else {
      prv_fast_fault(state, "disable", ret);
    }
  }

  pbl_mutex_unlock(&state->fast_lock);

  return ret;
}
#endif

const struct pbl_display_ops pbl_display_ssd1681_ops = {
  .init = prv_init,
  .enable = prv_enable,
  .disable = prv_disable,
  .set_rotated = prv_set_rotated,
  .update = prv_update,
  .clear = prv_clear,
};

#include PBL_DT_INSTANCES(solomon_ssd1681)
