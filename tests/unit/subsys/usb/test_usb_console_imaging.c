/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

// Console imaging over the CDC ACM function, as on the watch's USB-C console:
// the USB stack and CDC function are the real ones, the UDC is the test fake.

#define FAKE_NUM_EPS     8U
#define FAKE_CAPS        PBL_UDC_CAP_EP_ONE_DIR
#define FAKE_EP_IN_MASK  0xe3U
#define FAKE_EP_OUT_MASK 0x1fU

#include "fake_udc.h"

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <pbl/console/imaging.h>
#include <pbl/crc/crc.h>
#include <pbl/drivers/flash.h>
#include <pbl/drivers/uart/driver.h>
#include <pbl/usb/cdc_acm.h>
#include <pbl/util/base64.h>

#include <console/console_private.h>
#include <pbl_test.h>

#define USB_CDC_OUT_EP  0x02U
#define USB_CDC_OUT_NUM 2U
#define USB_CDC_IN_EP   0x85U
#define USB_CDC_IN_NUM  5U

#define REGION_ID   7U
#define REGION_ADDR 0x1000U
#define REGION_SIZE 0x1000U

#define CMD_ERASE           1U
#define CMD_WRITE           2U
#define CMD_CRC             3U
#define CMD_QUERY_REGION    4U
#define CMD_FINALIZE_REGION 5U

#define RESP_ERASE_DONE 128U
#define RESP_CRC        130U
#define RESP_REGION     131U
#define RESP_FINALIZED  132U

static uint8_t s_storage[0x4000];
static int s_erases;
static int s_writes;
static int s_finalized;

static char s_tx[2048];
static size_t s_tx_len;
static pbl_work_call_fn_t s_task_cb;
static uint8_t s_seq;

const struct pbl_flash *const FLASH = nullptr;

int pbl_flash_erase_async(const struct pbl_flash *flash, uint32_t addr, size_t len,
                          pbl_flash_erase_cb_t cb, void *arg) {
  memset(&s_storage[addr], 0xff, len);
  s_erases++;
  cb(0, arg);
  return 0;
}

int pbl_flash_write(const struct pbl_flash *flash, uint32_t addr, const void *buf, size_t len) {
  const uint8_t *src = buf;

  s_writes++;
  for (size_t i = 0; i < len; i++) {
    s_storage[addr + i] &= src[i];
  }
  return 0;
}

int pbl_flash_crc32(const struct pbl_flash *flash, uint32_t addr, size_t len, uint32_t *crc) {
  *crc = pbl_crc32(0, &s_storage[addr], len);
  return 0;
}

static int prv_query(uint32_t *address, uint32_t *size) {
  *address = REGION_ADDR;
  *size = REGION_SIZE;
  return 0;
}

static int prv_finalize(void) {
  s_finalized++;
  return 0;
}

PBL_CONSOLE_IMAGING_REGION_DEFINE(test_region, REGION_ID, prv_query, prv_finalize);

bool pbl_device_is_ready(const struct pbl_device *dev) {
  return true;
}

void pbl_console_lock(void) {
}

void pbl_console_unlock(void) {
}

void pbl_console_putchar(char c) {
  pbl_uart_poll_out(USB_CDC_ACM_UART(0), (uint8_t)c);
}

void pbl_console_flush(void) {
}

bool pbl_sys_work_call_from_isr(pbl_work_call_fn_t cb, void *data) {
  s_task_cb = cb;
  return true;
}

void pbl_sys_work_call_high_from_isr(pbl_work_call_fn_t cb, void *data) {
}

static void prv_text_input(char c) {
}

static void prv_rx(const struct pbl_uart *uart, uint8_t c, void *arg) {
  pbl_console__frame_input_from_isr((char)c, prv_text_input);
}

static size_t prv_encode(char *out, char channel, uint8_t seq, const void *payload, size_t len) {
  uint8_t raw[PBL_CONSOLE_FRAME_MTU + 5];
  size_t pos = 0;

  raw[0] = seq;
  memcpy(&raw[1], payload, len);
  const uint32_t crc = pbl_crc32(pbl_crc32(0, &channel, 1), raw, 1 + len);
  memcpy(&raw[1 + len], &crc, sizeof(crc));

  out[pos++] = 0x1b;
  out[pos++] = '_';
  out[pos++] = channel;
  pos += pbl_base64_encode(&out[pos], 1024, raw, 1 + len + sizeof(crc));
  out[pos++] = 0x1b;
  out[pos++] = '\\';
  return pos;
}

static size_t prv_frame_payload(char channel, const char *frame, size_t frame_len, uint8_t *payload,
                                size_t max_len) {
  uint8_t raw[PBL_CONSOLE_FRAME_MTU + 5];

  if (frame_len < 5U || frame[0] != 0x1b || frame[1] != '_' || frame[frame_len - 2U] != 0x1b ||
      frame[frame_len - 1U] != '\\') {
    return 0U;
  }
  const int raw_len = pbl_base64_decode(raw, sizeof(raw), frame + 3, frame_len - 5U);
  if (raw_len < 5 ||
      pbl_crc32(pbl_crc32(0, &channel, 1), raw, (size_t)raw_len) != PBL_CRC32_RESIDUE) {
    return 0U;
  }
  const size_t len = (size_t)raw_len - 5U;
  if (len > max_len) {
    return 0U;
  }
  memcpy(payload, &raw[1], len);
  return len;
}

// Inject a host transfer on the CDC OUT endpoint, in full-speed packets.
static void prv_inject(const uint8_t *data, size_t len) {
  while (len > 0U) {
    const size_t n = len < 64U ? len : 64U;

    pbl_test_assert(s_queued_buf[0][USB_CDC_OUT_NUM] != nullptr);
    memcpy(s_queued_buf[0][USB_CDC_OUT_NUM], data, n);
    s_cb->xfer_done(UDC, USB_CDC_OUT_EP, (int)n, nullptr);
    data += n;
    len -= n;
  }
}

// Let the host take what the CDC IN endpoint has queued.
static void prv_drain_in(void) {
  for (int guard = 0; guard < 64; guard++) {
    const int len = s_queued[1][USB_CDC_IN_NUM];

    if (len < 0) {
      return;
    }
    if (len > 0) {
      pbl_test_assert(s_tx_len + (size_t)len <= sizeof(s_tx));
      memcpy(&s_tx[s_tx_len], s_queued_buf[1][USB_CDC_IN_NUM], (size_t)len);
      s_tx_len += (size_t)len;
    }
    s_queued[1][USB_CDC_IN_NUM] = -1;
    s_cb->xfer_done(UDC, USB_CDC_IN_EP, len, nullptr);
  }
}

static void prv_send_frame(const void *payload, size_t len) {
  char frame[1024];
  const size_t frame_len = prv_encode(frame, CONSOLE_FRAME_CHANNEL_IMAGING, ++s_seq, payload, len);

  s_tx_len = 0U;
  prv_inject((const uint8_t *)frame, frame_len);
  if (s_task_cb != nullptr) {
    pbl_work_call_fn_t cb = s_task_cb;
    s_task_cb = nullptr;
    cb(nullptr);
  }
  prv_drain_in();
}

static size_t prv_imaging_response(uint8_t *payload, size_t max_len) {
  size_t pos = 0U;
  size_t len = 0U;

  while (pos < s_tx_len) {
    if (s_tx[pos] != 0x1b || pos + 1U >= s_tx_len || s_tx[pos + 1U] != '_') {
      pos++;
      continue;
    }
    size_t end = pos + 2U;
    while (end + 1U < s_tx_len && !(s_tx[end] == 0x1b && s_tx[end + 1U] == '\\')) {
      end++;
    }
    if (end + 1U >= s_tx_len) {
      break;
    }
    if (s_tx[pos + 2U] == CONSOLE_FRAME_CHANNEL_IMAGING) {
      len = prv_frame_payload(CONSOLE_FRAME_CHANNEL_IMAGING, &s_tx[pos], end + 2U - pos, payload,
                              max_len);
    }
    pos = end + 2U;
  }
  return len;
}

static void prv_put_u32(uint8_t *buf, uint32_t v) {
  buf[0] = (uint8_t)v;
  buf[1] = (uint8_t)(v >> 8);
  buf[2] = (uint8_t)(v >> 16);
  buf[3] = (uint8_t)(v >> 24);
}

static uint32_t prv_get_u32(const uint8_t *buf) {
  return (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) | ((uint32_t)buf[2] << 16) |
         ((uint32_t)buf[3] << 24);
}

PBL_TEST_SETUP(usb_console_imaging) {
  s_erases = 0;
  s_writes = 0;
  s_finalized = 0;
  s_tx_len = 0U;
  s_task_cb = nullptr;
}

PBL_TEST(usb_console_imaging, flash_over_cdc_console) {
  uint8_t req[64];
  uint8_t resp[16];
  static const uint8_t firmware[] = {0xdeU, 0xadU, 0xbeU, 0xefU, 0x01U, 0x02U, 0x03U};
  const struct pbl_uart_config cfg = {.baudrate = 115200U};
  size_t len;

  memset(s_queued, 0xff, sizeof(s_queued));
  pbl_test_assert_eq(pbl_usbd_enable(), 0);
  pbl_test_assert_eq(pbl_uart_early_init(USB_CDC_ACM_UART(0), &cfg), 0);
  pbl_test_assert_eq(pbl_uart_rx_enable(USB_CDC_ACM_UART(0), prv_rx, nullptr), 0);

  // Configure the device and open the CDC port with DTR.
  pbl_test_assert_eq(prv_request(PBL_USB_TYPE_STANDARD, PBL_USB_REQ_SET_CONFIGURATION, 1U, 0U, 0U),
                     0);
  pbl_test_assert_eq(prv_request(PBL_USB_TYPE_CLASS | PBL_USB_RECIP_INTERFACE, 0x22U, 1U, 0U, 0U),
                     0);
  pbl_test_assert(pbl_usb_cdc_acm_dtr(USB_CDC_ACM_UART(0)));

  // Query the recovery region over CDC.
  req[0] = CMD_QUERY_REGION;
  req[1] = REGION_ID;
  prv_send_frame(req, 2U);
  len = prv_imaging_response(resp, sizeof(resp));
  pbl_test_assert_eq(len, 9U);
  pbl_test_assert_eq(resp[0], RESP_REGION);
  pbl_test_assert_eq(prv_get_u32(&resp[1]), REGION_ADDR);
  pbl_test_assert_eq(prv_get_u32(&resp[5]), REGION_SIZE);

  // Erase, write and finalize over CDC.
  req[0] = CMD_ERASE;
  prv_put_u32(&req[1], REGION_ADDR);
  prv_put_u32(&req[5], REGION_SIZE);
  prv_send_frame(req, 9U);
  pbl_test_assert_eq(prv_imaging_response(resp, sizeof(resp)), 1U);
  pbl_test_assert_eq(resp[0], RESP_ERASE_DONE);
  pbl_test_assert_eq(s_erases, 1);

  req[0] = CMD_WRITE;
  prv_put_u32(&req[1], REGION_ADDR + 1U);
  memcpy(&req[5], firmware, sizeof(firmware));
  prv_send_frame(req, 5U + sizeof(firmware));
  pbl_test_assert_eq(s_writes, 1);
  pbl_test_assert_mem_eq(&s_storage[REGION_ADDR + 1U], firmware, sizeof(firmware));

  req[0] = CMD_CRC;
  prv_put_u32(&req[1], REGION_ADDR + 1U);
  prv_put_u32(&req[5], sizeof(firmware));
  prv_send_frame(req, 9U);
  len = prv_imaging_response(resp, sizeof(resp));
  pbl_test_assert_eq(len, 5U);
  pbl_test_assert_eq(resp[0], RESP_CRC);
  pbl_test_assert_eq(prv_get_u32(&resp[1]), pbl_crc32(0, firmware, sizeof(firmware)));

  req[0] = CMD_FINALIZE_REGION;
  req[1] = REGION_ID;
  prv_send_frame(req, 2U);
  pbl_test_assert_eq(prv_imaging_response(resp, sizeof(resp)), 1U);
  pbl_test_assert_eq(resp[0], RESP_FINALIZED);
  pbl_test_assert_eq(s_finalized, 1);
}
