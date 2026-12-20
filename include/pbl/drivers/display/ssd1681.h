/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <pbl/drivers/display/driver.h>
#include <pbl/drivers/display/ssd1681_fast.h>
#include <pbl/drivers/gpio.h>
#include <pbl/drivers/spi.h>
#include <pbl/kernel/mutex.h>
#include <pbl/kernel/work.h>

/**
 * @defgroup drivers_display_ssd1681 Solomon SSD1681 e-paper
 * @ingroup drivers_display
 * @brief @ref drivers_display driver for the Solomon SSD1681 e-paper controller.
 *
 * The SSD1681 holds a 200x200 monochrome image and updates the panel from its own RAM. A frame
 * is sent over 4-wire SPI with a GPIO for data/command, with a GPIO reset and a busy input. The
 * class framebuffer is @ref PBL_DISPLAY_FORMAT_MONO with the leftmost pixel in the least
 * significant bit; the controller's RAM takes the most significant bit first, so the driver
 * reverses the bits in each row as it sends it.
 *
 * Updates perform a full OTP-waveform refresh for the addressed rows, synchronous in the calling
 * task. With @c CONFIG_DISPLAY_SSD1681_FAST_REFRESH built in and enabled at runtime through
 * pbl_display_ssd1681_set_fast_refresh(), updates are planned per pixel: only changed pixels are
 * driven, using the two RAM planes as a HOLD/BLACK/WHITE selector and a volatile one-frame LUT
 * loaded with command 0x32. The init sequence, LUT and voltage values remain bench-verified
 * templates; command 0x30 (OTP waveform programming) is never sent.
 *
 * @code{.c}
 * PBL_DISPLAY_SSD1681_DEFINE(s_display, "display", &s_spi1, 0, 4000000, PBL_SPI_MODE_0,
 *                            PBL_GPIO(&dt_gpio1, 5, 0), PBL_GPIO(&dt_gpio1, 6, 0),
 *                            PBL_GPIO(&dt_gpio1, 7, 0), 0);
 * @endcode
 * @{
 */

#define SSD1681_WIDTH       200U
#define SSD1681_HEIGHT      200U
#define SSD1681_WIDTH_BYTES (SSD1681_WIDTH / 8U)

/** @cond INTERNAL_HIDDEN */
struct pbl_display_ssd1681_state {
  const struct pbl_display *owner;
  bool rotated;
  bool enabled;
#ifdef CONFIG_DISPLAY_SSD1681_FAST_REFRESH
  bool fast_enabled;
  bool fast_partial_prepared;
  bool fast_analog_on;
  bool fast_clean_needed;
  bool fast_ending_pending;
  bool fast_fault;
  uint32_t fast_scans_since_clean;
  struct ssd1681_fast_state fast;
  struct pbl_delayed_work fast_work;
  struct pbl_mutex fast_lock;
#endif
};
/** @endcond */

/** @brief SSD1681 e-paper display. */
struct pbl_display_ssd1681 {
  /** Display. */
  struct pbl_display disp;
  /** Driver runtime state. */
  struct pbl_display_ssd1681_state *state;
  /** SPI device. */
  struct pbl_spi_dev spi;
  /** Data/command GPIO, high for data. */
  struct pbl_gpio dc;
  /** Reset GPIO, active low. */
  struct pbl_gpio reset;
  /** Busy input, high while the controller is busy. */
  struct pbl_gpio busy;
};

/** @cond INTERNAL_HIDDEN */
extern const struct pbl_display_ops pbl_display_ssd1681_ops;
/** @endcond */

/**
 * @brief Define an SSD1681 e-paper display.
 *
 * @param sym Symbol of the display.
 * @param _name Name.
 * @param _bus SPI bus.
 * @param _cs Chip select number.
 * @param _max_hz Clock frequency in Hz.
 * @param _mode SPI mode flags, @c PBL_SPI_*.
 * @param _dc Data/command GPIO.
 * @param _reset Reset GPIO.
 * @param _busy Busy input GPIO.
 * @param _rotation Panel rotation, 0 or 180 degrees.
 */
#define PBL_DISPLAY_SSD1681_DEFINE(sym, _name, _bus, _cs, _max_hz, _mode, _dc, _reset, _busy,   \
                                   _rotation)                                                   \
  static_assert((_rotation) == 0 || (_rotation) == 180, "rotation of 0 or 180 degrees");        \
  PBL_DISPLAY_STATE_DEFINE(sym);                                                                \
  static struct pbl_display_ssd1681_state sym##_ssd1681_state;                                  \
  PBL_DEVICE_INSTANCE(sym, struct pbl_display_ssd1681, struct pbl_display, disp) {              \
    .disp = PBL_DISPLAY_INIT(sym, _name, &(_bus)->dev, &pbl_display_ssd1681_ops, SSD1681_WIDTH, \
                             SSD1681_HEIGHT, PBL_DISPLAY_FORMAT_MONO, (_rotation) == 180,       \
                             .max_update_rows = 0U),                                            \
    .state = &sym##_ssd1681_state, .spi = PBL_SPI_DEV(_bus, _cs, _max_hz, _mode), .dc = _dc,    \
    .reset = _reset, .busy = _busy,                                                             \
  }

#ifdef CONFIG_DISPLAY_SSD1681_FAST_REFRESH
/**
 * @brief Enable or disable the experimental per-pixel fast refresh mode.
 *
 * Enabling starts with a clean refresh and resets pixel state. Disabling cancels pending scans,
 * performs one full clean refresh of the last image and resets pixel state. Fast refresh is off
 * by default.
 *
 * @param disp Display.
 * @param enabled Enable fast refresh.
 * @return 0, @c -ENODEV if the display is off, or @c -ENOTSUP if the display is not an SSD1681.
 */
int pbl_display_ssd1681_set_fast_refresh(const struct pbl_display *disp, bool enabled);
#endif

/** @} */
