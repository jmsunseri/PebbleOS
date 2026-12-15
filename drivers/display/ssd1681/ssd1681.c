/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <string.h>

#include <pbl/devicetree.h>
#include <pbl/drivers/display/ssd1681.h>
#include <pbl/kernel/delay.h>
#include <pbl/util/bitops.h>
#include <pbl/util/misc.h>

#define CMD_DRIVER_OUTPUT_CONTROL 0x01U
#define CMD_DATA_ENTRY_MODE       0x11U
#define CMD_SW_RESET              0x12U
#define CMD_TEMP_SENSOR_CONTROL   0x18U
#define CMD_MASTER_ACTIVATION     0x20U
#define CMD_DISPLAY_UPDATE_CTRL_1 0x21U
#define CMD_DISPLAY_UPDATE_CTRL_2 0x22U
#define CMD_WRITE_RAM             0x24U
#define CMD_WRITE_RAM_OLD         0x26U
#define CMD_BORDER_WAVEFORM       0x3CU
#define CMD_RAM_X_START_END       0x44U
#define CMD_RAM_Y_START_END       0x45U
#define CMD_RAM_X_COUNTER         0x4EU
#define CMD_RAM_Y_COUNTER         0x4FU
#define CMD_DEEP_SLEEP            0x10U

#define RESET_LOW_MS    10U
#define RESET_SETTLE_MS 10U
#define BUSY_POLL_US    1000U
#define BUSY_TIMEOUT_MS 5000U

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

static int prv_refresh(const struct pbl_display_ssd1681 *ssd) {
  int ret;

  // OTP waveform full refresh: enable clock/analog, display, then disable analog/clock
  ret = prv_cmd1(ssd, CMD_DISPLAY_UPDATE_CTRL_2, 0xF7U);
  if (ret != 0) {
    return ret;
  }

  ret = prv_cmd(ssd, CMD_MASTER_ACTIVATION, nullptr, 0U);
  if (ret != 0) {
    return ret;
  }

  return prv_wait_busy(ssd);
}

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

static int prv_init(const struct pbl_display *disp) {
  const struct pbl_display_ssd1681 *ssd = prv_ssd(disp);
  struct pbl_display_ssd1681_state *state = ssd->state;
  int ret;

  *state = (struct pbl_display_ssd1681_state){0};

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
  }

  return ret;
}

static int prv_disable(const struct pbl_display *disp) {
  const struct pbl_display_ssd1681 *ssd = prv_ssd(disp);
  struct pbl_display_ssd1681_state *state = ssd->state;

  if (!state->enabled) {
    return 0;
  }

  state->enabled = false;

  // Deep sleep mode 1
  return prv_cmd1(ssd, CMD_DEEP_SLEEP, 0x01U);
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

  pbl_display_complete(disp, 0);

  return 0;
}

static int prv_clear(const struct pbl_display *disp) {
  const struct pbl_display_ssd1681 *ssd = prv_ssd(disp);

  if (!ssd->state->enabled) {
    return -ENODEV;
  }

  return prv_panel_clear(ssd);
}

const struct pbl_display_ops pbl_display_ssd1681_ops = {
  .init = prv_init,
  .enable = prv_enable,
  .disable = prv_disable,
  .set_rotated = prv_set_rotated,
  .update = prv_update,
  .clear = prv_clear,
};

#include PBL_DT_INSTANCES(solomon_ssd1681)
