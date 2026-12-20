/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <pbl/drivers/clk.h>
#include <pbl/drivers/pinctrl.h>
#include <pbl/drivers/usb/udc.h>
#include <pbl/drivers/usb/udc/driver.h>
#include <pbl/kernel/irq.h>
#include <pbl/util/bits.h>

#include <pbl_test.h>

// Mock MUSB controller at its SF32LB52 addresses.
#define USB_BASE  0x50047000UL
#define SYS_BASE  0x5000B000UL
#define USB_SIZE  0x400U
#define MAX_EPS   8U
#define FIFO_SIZE 64U

#define REG8(off)  (s_regs[(off)])
#define REG16(off) ((uint16_t)(s_regs[(off)] | (s_regs[(off) + 1U] << 8)))
#define REG32(off)                                                                     \
  ((uint32_t)(s_regs[(off)] | (s_regs[(off) + 1U] << 8) | (s_regs[(off) + 2U] << 16) | \
              ((uint32_t)s_regs[(off) + 3U] << 24)))
#define SET16(off, v)                         \
  do {                                        \
    s_regs[(off)] = (uint8_t)(v);             \
    s_regs[(off) + 1U] = (uint8_t)((v) >> 8); \
  } while (0)

static uint8_t s_regs[USB_SIZE];
static uint8_t s_syscfg[0x1000];
static uint8_t s_ep[MAX_EPS][0x10];
static uint8_t s_index;

// FIFO access is modelled per endpoint: writes go to the TX FIFO and reads
// come from the RX FIFO, enough to drive both directions of the driver.
static uint8_t s_tx_fifo[MAX_EPS][FIFO_SIZE];
static size_t s_tx_len[MAX_EPS];
static uint8_t s_rx_fifo[MAX_EPS][FIFO_SIZE];
static size_t s_rx_len[MAX_EPS];
static size_t s_rx_pos[MAX_EPS];

static uint16_t prv_ep16(uint8_t ep, uint32_t off) {
  return (uint16_t)(s_ep[ep][off] | ((uint16_t)s_ep[ep][off + 1U] << 8));
}

static int s_clk_enables;
static int s_clk_disables;
static int s_clk_assigns;
static int s_irq_enables;
static int s_deepwfi_holds;
static int s_deepwfi_releases;

const struct pbl_udc *test_musb_udc(void);
const struct pbl_udc_ops *test_musb_ops(void);
void test_musb_isr(void);
void test_musb_reset(void);

// The driver's operands are all aligned to the register width.
static uint8_t *prv_ptr(uintptr_t addr) {
  if (addr >= SYS_BASE && addr < SYS_BASE + sizeof(s_syscfg)) {
    return &s_syscfg[addr - SYS_BASE];
  }
  if (addr < USB_BASE || addr >= USB_BASE + sizeof(s_regs)) {
    return nullptr;
  }

  uint32_t off = (uint32_t)(addr - USB_BASE);
  if (off >= 0x10U && off < 0x20U) {
    return &s_ep[s_index][off - 0x10U];
  }
  return &s_regs[off];
}

static uint32_t prv_fifo_ep(uintptr_t addr) {
  if (addr < USB_BASE + 0x20U || addr >= USB_BASE + 0x40U) {
    return UINT32_MAX;
  }
  uint32_t off = (uint32_t)(addr - USB_BASE - 0x20U);
  if ((off % 4U) != 0U) {
    return UINT32_MAX;
  }
  uint32_t n = off / 4U;
  return n < MAX_EPS ? n : UINT32_MAX;
}

uint8_t test_mmio_readb(uintptr_t addr) {
  uint32_t n = prv_fifo_ep(addr);

  if (n != UINT32_MAX) {
    return s_rx_pos[n] < s_rx_len[n] ? s_rx_fifo[n][s_rx_pos[n]++] : 0U;
  }

  uint8_t *p = prv_ptr(addr);
  return p != nullptr ? *p : 0U;
}

uint16_t test_mmio_readw(uintptr_t addr) {
  uint32_t n = prv_fifo_ep(addr);

  if (n != UINT32_MAX) {
    uint16_t v = test_mmio_readb(addr);
    v |= (uint16_t)((uint16_t)test_mmio_readb(addr) << 8);
    return v;
  }

  uint8_t *p = prv_ptr(addr);
  if (p == nullptr) {
    return 0U;
  }
  return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

uint32_t test_mmio_readl(uintptr_t addr) {
  uint32_t n = prv_fifo_ep(addr);

  if (n != UINT32_MAX) {
    uint32_t v = 0U;
    for (uint32_t i = 0U; i < 4U; i++) {
      v |= (uint32_t)test_mmio_readb(addr) << (8U * i);
    }
    return v;
  }

  uint8_t *p = prv_ptr(addr);
  if (p == nullptr) {
    return 0U;
  }
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

void test_mmio_writeb(uint8_t val, uintptr_t addr) {
  uint32_t n = prv_fifo_ep(addr);

  if (n != UINT32_MAX) {
    if (s_tx_len[n] < FIFO_SIZE) {
      s_tx_fifo[n][s_tx_len[n]++] = val;
    }
    return;
  }

  uint8_t *p = prv_ptr(addr);
  if (p == nullptr) {
    return;
  }
  if (addr == USB_BASE + 0x0eU) {
    s_index = val;
  }
  *p = val;
}

void test_mmio_writew(uint16_t val, uintptr_t addr) {
  uint32_t n = prv_fifo_ep(addr);

  if (n != UINT32_MAX) {
    test_mmio_writeb((uint8_t)val, addr);
    test_mmio_writeb((uint8_t)(val >> 8), addr);
    return;
  }

  uint8_t *p = prv_ptr(addr);
  if (p != nullptr) {
    p[0] = (uint8_t)val;
    p[1] = (uint8_t)(val >> 8);
  }
}

void test_mmio_writel(uint32_t val, uintptr_t addr) {
  uint32_t n = prv_fifo_ep(addr);

  if (n != UINT32_MAX) {
    for (uint32_t i = 0U; i < 4U; i++) {
      test_mmio_writeb((uint8_t)(val >> (8U * i)), addr);
    }
    return;
  }

  uint8_t *p = prv_ptr(addr);
  if (p != nullptr) {
    p[0] = (uint8_t)val;
    p[1] = (uint8_t)(val >> 8);
    p[2] = (uint8_t)(val >> 16);
    p[3] = (uint8_t)(val >> 24);
  }
}

// Clock, pinctrl, IRQ and idle stubs used by the driver.
int pbl_clk_assign(const struct pbl_clk_assigned *assigned) {
  s_clk_assigns++;
  return 0;
}

int pbl_clk_enable(const struct pbl_clk *clk) {
  s_clk_enables++;
  return 0;
}

int pbl_clk_disable(const struct pbl_clk *clk) {
  s_clk_disables++;
  return 0;
}

int pbl_clk_get_rate(const struct pbl_clk *clk, uint64_t *rate) {
  *rate = 60000000ULL * 1000ULL;
  return 0;
}

int pbl_pinctrl_select_state(const struct pbl_pinctrl *pinctrl, enum pbl_pinctrl_state_id id) {
  return 0;
}

void pbl_irq_enable(pbl_irq_t irq) {
  s_irq_enables++;
}

void pbl_irq_clear_pending(pbl_irq_t irq) {
}

int pbl_clk_sf32lb_deepwfi_hold(void) {
  s_deepwfi_holds++;
  return 0;
}

void pbl_clk_sf32lb_deepwfi_release(void) {
  s_deepwfi_releases++;
}

// UDC callbacks.
static enum pbl_udc_event s_last_event;
static int s_events;
static uint8_t s_setup[8];

static int s_xfer_ep = -1;
static int s_xfer_ret;

static void prv_event(const struct pbl_udc *udc, enum pbl_udc_event evt, const uint8_t *setup,
                      void *arg) {
  s_events++;
  s_last_event = evt;
  if (setup != nullptr) {
    memcpy(s_setup, setup, sizeof(s_setup));
  }
}

static void prv_xfer(const struct pbl_udc *udc, uint8_t ep, int ret, void *arg) {
  s_xfer_ep = ep;
  s_xfer_ret = ret;
}

static const struct pbl_udc_callbacks s_cb = {
  .event = prv_event,
  .xfer_done = prv_xfer,
};

static void prv_reset_model(void) {
  memset(s_regs, 0, sizeof(s_regs));
  memset(s_syscfg, 0, sizeof(s_syscfg));
  memset(s_ep, 0, sizeof(s_ep));
  memset(s_tx_fifo, 0, sizeof(s_tx_fifo));
  memset(s_rx_fifo, 0, sizeof(s_rx_fifo));
  memset(s_tx_len, 0, sizeof(s_tx_len));
  memset(s_rx_len, 0, sizeof(s_rx_len));
  memset(s_rx_pos, 0, sizeof(s_rx_pos));
  s_index = 0U;
  s_clk_enables = 0;
  s_clk_disables = 0;
  s_clk_assigns = 0;
  s_irq_enables = 0;
  s_deepwfi_holds = 0;
  s_deepwfi_releases = 0;
  s_events = 0;
  s_last_event = (enum pbl_udc_event)0;
  memset(s_setup, 0, sizeof(s_setup));
  s_xfer_ep = -1;
  s_xfer_ret = 0;
  test_musb_reset();
}

static void prv_load_setup(const uint8_t *setup) {
  memcpy(s_rx_fifo[0], setup, 8U);
  s_rx_len[0] = 8U;
  s_rx_pos[0] = 0U;
  s_ep[0][8] = 8U;         // COUNT0
  s_ep[0][2] = PBL_BIT(0); // CSR0.RXPKTRDY
  s_ep[0][3] = 0U;
  SET16(0x02, PBL_BIT(0)); // INTRTX endpoint 0
}

PBL_TEST_SETUP(musb) {
  prv_reset_model();
  pbl_udc_register(test_musb_udc(), &s_cb, nullptr);
}

PBL_TEST(musb, init_phy_and_clock) {
  const struct pbl_udc *udc = test_musb_udc();
  const struct pbl_udc_ops *ops = test_musb_ops();

  pbl_test_assert_eq(ops->init(udc), 0);

  // LB52 HPSYS_CFG layout: USBCR at 0x40, ANAU_CR at 0x88; LB57 offsets untouched.
  pbl_test_assert_eq(s_syscfg[0x40] & (PBL_BIT(0) | PBL_BIT(5) | PBL_BIT(6)),
                     PBL_BIT(0) | PBL_BIT(5) | PBL_BIT(6));
  pbl_test_assert_eq(s_syscfg[0x88] & PBL_BIT(0), PBL_BIT(0));
  pbl_test_assert_eq(s_syscfg[0x3c], 0U);
  pbl_test_assert_eq(s_syscfg[0x44], 0U);
  pbl_test_assert_eq(REG8(0x370) & (PBL_BIT(2) | PBL_BIT(3)), PBL_BIT(2) | PBL_BIT(3));

  pbl_test_assert_eq(s_clk_assigns, 1);
  pbl_test_assert_eq(s_clk_enables, 1);
  pbl_test_assert_eq(s_clk_disables, 1);
  pbl_test_assert_eq(s_irq_enables, 1);
  pbl_test_assert_eq(REG16(0x06), PBL_BIT(0));                          // INTRTXE.ep0
  pbl_test_assert_eq(REG8(0x0b), PBL_BIT(0) | PBL_BIT(1) | PBL_BIT(2)); // RESET/SUSPEND/RESUME
  pbl_test_assert_eq(REG8(0x01), 0U);                                   // disconnected, full speed
}

PBL_TEST(musb, connect_disconnect) {
  const struct pbl_udc *udc = test_musb_udc();
  const struct pbl_udc_ops *ops = test_musb_ops();

  pbl_test_assert_eq(ops->init(udc), 0);
  pbl_test_assert_eq(ops->enable(udc), 0);
  pbl_test_assert_eq(REG8(0x01) & 0x40U, 0x40U); // SOFT_CONN
  pbl_test_assert_eq(s_clk_enables, 2);
  pbl_test_assert_eq(ops->enable(udc), 0); // already connected
  pbl_test_assert_eq(s_clk_enables, 2);

  pbl_test_assert_eq(ops->disable(udc), 0);
  pbl_test_assert_eq(REG8(0x01) & 0x40U, 0U);
  pbl_test_assert_eq(s_clk_disables, 2);
  pbl_test_assert_eq(s_deepwfi_holds, 1);
  pbl_test_assert_eq(s_deepwfi_releases, 1);
}

PBL_TEST(musb, bus_reset) {
  const struct pbl_udc *udc = test_musb_udc();
  const struct pbl_udc_ops *ops = test_musb_ops();

  pbl_test_assert_eq(ops->init(udc), 0);
  s_events = 0;
  REG8(0x0a) = PBL_BIT(2); // INTRUSB.RESET
  test_musb_isr();
  pbl_test_assert_eq(s_events, 2);
  pbl_test_assert_eq(s_last_event, PBL_UDC_EVENT_ENUMERATED);
  pbl_test_assert_eq(REG8(0x00), 0U); // FADDR
  pbl_test_assert_eq(REG16(0x06), PBL_BIT(0));
  pbl_test_assert_eq(REG16(0x08), 0U);
}

PBL_TEST(musb, setup_and_in_control_stage) {
  const struct pbl_udc *udc = test_musb_udc();
  const struct pbl_udc_ops *ops = test_musb_ops();
  static const uint8_t setup[8] = {0x80U, 0x06U, 0x00U, 0x01U, 0x00U, 0x00U, 18U, 0U};
  const uint8_t reply[18] = {0x12U, 0x01U, 0x00U, 0x02U};

  pbl_test_assert_eq(ops->init(udc), 0);
  pbl_test_assert_eq(ops->set_address(udc, 5U), 0);
  s_events = 0;
  prv_load_setup(setup);
  test_musb_isr();

  pbl_test_assert_eq(s_events, 1);
  pbl_test_assert_eq(s_last_event, PBL_UDC_EVENT_SETUP);
  pbl_test_assert_mem_eq(s_setup, setup, sizeof(setup));

  s_xfer_ep = -1;
  pbl_test_assert_eq(ops->ep_queue(udc, PBL_UDC_EP_IN, (void *)reply, sizeof(reply)), 0);
  pbl_test_assert_eq(s_tx_len[0], sizeof(reply));
  pbl_test_assert_mem_eq(s_tx_fifo[0], reply, sizeof(reply));
  pbl_test_assert_eq(s_ep[0][2] & (PBL_BIT(1) | PBL_BIT(3)), PBL_BIT(1) | PBL_BIT(3));

  // Complete the status stage; the address and the IN transfer complete.
  s_ep[0][2] = 0U;
  s_ep[0][3] = 0U;
  SET16(0x02, PBL_BIT(0));
  test_musb_isr();
  pbl_test_assert_eq(REG8(0x00), 5U);
  pbl_test_assert_eq(s_xfer_ep, PBL_UDC_EP_IN);
  pbl_test_assert_eq(s_xfer_ret, (int)sizeof(reply));
}

PBL_TEST(musb, fixed_fifo_bulk_in_out) {
  const struct pbl_udc *udc = test_musb_udc();
  const struct pbl_udc_ops *ops = test_musb_ops();
  uint8_t tx[64];
  uint8_t rx[8];
  static const uint8_t payload[8] = {1U, 2U, 3U, 4U, 5U, 6U, 7U, 8U};

  for (size_t i = 0U; i < sizeof(tx); i++) {
    tx[i] = (uint8_t)(i ^ 0xa5U);
  }

  pbl_test_assert_eq(ops->init(udc), 0);
  pbl_test_assert_eq(ops->ep_enable(udc, 0x81U, PBL_UDC_EP_BULK, 64U), 0);
  pbl_test_assert_eq(prv_ep16(1U, 0U), 64U); // TXMAXP
  pbl_test_assert_eq(prv_ep16(1U, 2U) & (PBL_BIT(13) | PBL_BIT(6) | PBL_BIT(3)),
                     PBL_BIT(13) | PBL_BIT(6) | PBL_BIT(3));
  pbl_test_assert_eq(REG8(0x62), 0U); // fixed FIFO: TXFIFOSZ not programmed
  pbl_test_assert_eq(REG8(0x63), 0U); // fixed FIFO: RXFIFOSZ not programmed
  pbl_test_assert_eq(REG16(0x64), 0U);
  pbl_test_assert_eq(REG16(0x66), 0U);
  pbl_test_assert_eq(REG16(0x06) & PBL_BIT(1), PBL_BIT(1));

  s_tx_len[1] = 0U;
  s_xfer_ep = -1;
  pbl_test_assert_eq(ops->ep_queue(udc, 0x81U, tx, sizeof(tx)), 0);
  pbl_test_assert_eq(s_tx_len[1], sizeof(tx));
  pbl_test_assert_mem_eq(s_tx_fifo[1], tx, sizeof(tx));
  pbl_test_assert_eq(s_ep[1][2] & PBL_BIT(0), PBL_BIT(0)); // TXPKTRDY

  // The host took the packet: TXPKTRDY clears and the IN interrupt reports completion.
  s_ep[1][2] &= (uint8_t)~PBL_BIT(0);
  SET16(0x02, PBL_BIT(1));
  test_musb_isr();
  pbl_test_assert_eq(s_xfer_ep, 0x81U);
  pbl_test_assert_eq(s_xfer_ret, (int)sizeof(tx));

  pbl_test_assert_eq(ops->ep_enable(udc, 0x02U, PBL_UDC_EP_BULK, 64U), 0);
  pbl_test_assert_eq(REG16(0x08) & PBL_BIT(2), PBL_BIT(2));
  memset(rx, 0, sizeof(rx));
  s_xfer_ep = -1;
  pbl_test_assert_eq(ops->ep_queue(udc, 0x02U, rx, sizeof(rx)), 0);

  memcpy(s_rx_fifo[2], payload, sizeof(payload));
  s_rx_len[2] = sizeof(payload);
  s_rx_pos[2] = 0U;
  s_ep[2][8] = sizeof(payload); // RXCOUNT
  s_ep[2][6] = PBL_BIT(0);      // RXCSR.RXPKTRDY
  s_ep[2][7] = 0U;
  SET16(0x04, PBL_BIT(2));
  test_musb_isr();
  pbl_test_assert_mem_eq(rx, payload, sizeof(payload));
  pbl_test_assert_eq(s_xfer_ep, 0x02U);
  pbl_test_assert_eq(s_xfer_ret, (int)sizeof(payload));
  pbl_test_assert_eq(s_ep[2][6] & PBL_BIT(0), 0U);
}
