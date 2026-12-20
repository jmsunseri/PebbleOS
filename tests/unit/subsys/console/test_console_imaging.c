/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <pbl/console/console.h>
#include <pbl/console/imaging.h>
#include <pbl/crc/crc.h>
#include <pbl/drivers/flash.h>
#include <pbl/kernel/work.h>
#include <pbl/util/base64.h>

#include <console/console_private.h>
#include <pbl_test.h>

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
#define RESP_ERROR      193U

static uint8_t s_storage[0x4000];
static int s_erases;
static int s_writes;
static int s_finalized;
static int s_erase_ret;

static char s_tx[2048];
static size_t s_tx_len;
static pbl_work_call_fn_t s_task_cb;

const struct pbl_flash *const FLASH = nullptr;

int pbl_flash_erase_async(const struct pbl_flash *flash, uint32_t addr, size_t len,
                          pbl_flash_erase_cb_t cb, void *arg) {
  if (s_erase_ret != 0) {
    return s_erase_ret;
  }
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

void pbl_console_lock(void) {
}

void pbl_console_unlock(void) {
}

void pbl_console_putchar(char c) {
  if (s_tx_len < sizeof(s_tx)) {
    s_tx[s_tx_len++] = c;
  }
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

static uint8_t s_seq;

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

static void prv_feed(const void *payload, size_t len) {
  char frame[1024];
  const size_t frame_len = prv_encode(frame, CONSOLE_FRAME_CHANNEL_IMAGING, ++s_seq, payload, len);

  for (size_t i = 0; i < frame_len; i++) {
    pbl_console__frame_input_from_isr(frame[i], prv_text_input);
  }
  if (s_task_cb != nullptr) {
    pbl_work_call_fn_t cb = s_task_cb;
    s_task_cb = nullptr;
    cb(nullptr);
  }
}

// Point at the response frame of the imaging channel in s_tx, skipping the ack frame.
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

PBL_TEST_SETUP(console_imaging) {
  memset(s_storage, 0xff, sizeof(s_storage));
  s_erases = 0;
  s_writes = 0;
  s_finalized = 0;
  s_erase_ret = 0;
  s_tx_len = 0U;
  s_task_cb = nullptr;
}

PBL_TEST(console_imaging, query_region) {
  const uint8_t req[] = {CMD_QUERY_REGION, REGION_ID};
  uint8_t resp[16];
  size_t len;

  prv_feed(req, sizeof(req));
  len = prv_imaging_response(resp, sizeof(resp));
  pbl_test_assert_eq(len, 9U);
  pbl_test_assert_eq(resp[0], RESP_REGION);
  pbl_test_assert_eq(prv_get_u32(&resp[1]), REGION_ADDR);
  pbl_test_assert_eq(prv_get_u32(&resp[5]), REGION_SIZE);
}

PBL_TEST(console_imaging, query_unknown_region) {
  const uint8_t req[] = {CMD_QUERY_REGION, 8U};
  uint8_t resp[16];

  prv_feed(req, sizeof(req));
  pbl_test_assert_eq(prv_imaging_response(resp, sizeof(resp)), 1U);
  pbl_test_assert_eq(resp[0], RESP_ERROR);
}

PBL_TEST(console_imaging, erase_write_crc_finalize) {
  uint8_t req[64];
  uint8_t resp[16];
  static const uint8_t image[] = {0x12U, 0x34U, 0x56U, 0x78U, 0x9aU};
  size_t len;

  // Erase
  req[0] = CMD_ERASE;
  prv_put_u32(&req[1], REGION_ADDR);
  prv_put_u32(&req[5], REGION_SIZE);
  memset(s_storage, 0x55, sizeof(s_storage));
  prv_feed(req, 9U);
  pbl_test_assert_eq(prv_imaging_response(resp, sizeof(resp)), 1U);
  pbl_test_assert_eq(resp[0], RESP_ERASE_DONE);
  pbl_test_assert_eq(s_erases, 1);
  pbl_test_assert_eq(s_storage[REGION_ADDR], 0xffU);
  pbl_test_assert_eq(s_storage[REGION_ADDR + REGION_SIZE - 1U], 0xffU);
  pbl_test_assert_eq(s_storage[REGION_ADDR - 1U], 0x55U);

  // Write
  req[0] = CMD_WRITE;
  prv_put_u32(&req[1], REGION_ADDR + 2U);
  memcpy(&req[5], image, sizeof(image));
  s_tx_len = 0U;
  prv_feed(req, 5U + sizeof(image));
  pbl_test_assert_eq(s_writes, 1);
  pbl_test_assert_mem_eq(&s_storage[REGION_ADDR + 2U], image, sizeof(image));

  // CRC over the written range
  req[0] = CMD_CRC;
  prv_put_u32(&req[1], REGION_ADDR + 2U);
  prv_put_u32(&req[5], sizeof(image));
  prv_feed(req, 9U);
  len = prv_imaging_response(resp, sizeof(resp));
  pbl_test_assert_eq(len, 5U);
  pbl_test_assert_eq(resp[0], RESP_CRC);
  pbl_test_assert_eq(prv_get_u32(&resp[1]), pbl_crc32(0, image, sizeof(image)));

  // Finalize
  req[0] = CMD_FINALIZE_REGION;
  req[1] = REGION_ID;
  prv_feed(req, 2U);
  len = prv_imaging_response(resp, sizeof(resp));
  pbl_test_assert_eq(len, 1U);
  pbl_test_assert_eq(resp[0], RESP_FINALIZED);
  pbl_test_assert_eq(s_finalized, 1);
}

PBL_TEST(console_imaging, erase_failure) {
  const uint8_t req[] = {CMD_ERASE, 0x00U, 0x10U, 0x00U, 0x00U, 0x00U, 0x10U, 0x00U, 0x00U};
  uint8_t resp[16];

  s_erase_ret = -EIO;
  prv_feed(req, sizeof(req));
  pbl_test_assert_eq(prv_imaging_response(resp, sizeof(resp)), 1U);
  pbl_test_assert_eq(resp[0], RESP_ERROR);
  pbl_test_assert_eq(s_erases, 0);
}

PBL_TEST(console_imaging, malformed_write) {
  const uint8_t req[] = {CMD_WRITE, 0x00U, 0x10U, 0x00U, 0x00U};
  uint8_t resp[16];

  prv_feed(req, sizeof(req));
  pbl_test_assert_eq(prv_imaging_response(resp, sizeof(resp)), 1U);
  pbl_test_assert_eq(resp[0], RESP_ERROR);
  pbl_test_assert_eq(s_writes, 0);
}
