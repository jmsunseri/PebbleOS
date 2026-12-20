/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

// An SF32LB52-like controller: EP1 shared, EP2-4 OUT only, EP5-7 IN only
#define FAKE_NUM_EPS     8U
#define FAKE_CAPS        PBL_UDC_CAP_EP_ONE_DIR
#define FAKE_EP_IN_MASK  0xe3U
#define FAKE_EP_OUT_MASK 0x1fU

#include "fake_udc.h"

#include <pbl/util/byteorder.h>
#include <pbl/util/size.h>

#define EP(addr, type, mps, interval)          \
  {                                            \
    .bLength = sizeof(struct pbl_usb_desc_ep), \
    .bDescriptorType = PBL_USB_DESC_ENDPOINT,  \
    .bEndpointAddress = (addr),                \
    .bmAttributes = (type),                    \
    .wMaxPacketSize = PBL_CPU_TO_LE16(mps),    \
    .bInterval = (interval),                   \
  }

static const struct PBL_PACKED {
  struct pbl_usb_desc_iface iface;
  struct pbl_usb_desc_ep in1;
  struct pbl_usb_desc_ep out1;
  struct pbl_usb_desc_ep in2;
  struct pbl_usb_desc_ep out2;
  struct pbl_usb_desc_ep in3;
} s_desc = {
  .iface =
      {
        .bLength = sizeof(struct pbl_usb_desc_iface),
        .bDescriptorType = PBL_USB_DESC_INTERFACE,
        .bNumEndpoints = 5U,
        .bInterfaceClass = 0xffU,
      },
  .in1 = EP(0x81U, PBL_UDC_EP_INTERRUPT, 16U, 1U),
  .out1 = EP(0x01U, PBL_UDC_EP_BULK, 64U, 0U),
  .in2 = EP(0x82U, PBL_UDC_EP_BULK, 64U, 0U),
  .out2 = EP(0x02U, PBL_UDC_EP_BULK, 64U, 0U),
  .in3 = EP(0x83U, PBL_UDC_EP_BULK, 64U, 0U),
};

PBL_USBD_FUNCTION_DEFINE(a_masked) = {
  .desc = &s_desc,
  .desc_len = sizeof(s_desc),
};

PBL_TEST_SETUP(usbd_endpoint_masks) {
  pbl_test_assert(pbl_udc_ep_supported(UDC, 0x81U));
  pbl_test_assert(pbl_udc_ep_supported(UDC, 0x02U));
  pbl_test_assert(!pbl_udc_ep_supported(UDC, 0x83U));
  pbl_test_assert(!pbl_udc_ep_supported(UDC, 0x84U));
  pbl_test_assert(!pbl_udc_ep_supported(UDC, 0x05U));
  pbl_test_assert_eq(pbl_usbd_enable(), 0);
  pbl_test_assert(s_connected);
}

PBL_TEST(usbd_endpoint_masks, assignment) {
  const struct pbl_usbd_function *fn = PBL_USBD_FUNCTION(a_masked);

  // EP1 is taken IN, EP2 OUT, then IN skips EP3/EP4, OUT skips EP1/EP2, IN uses EP5/EP6
  pbl_test_assert_eq(pbl_usbd_ep(fn, 0x81U), 0x81U);
  pbl_test_assert_eq(pbl_usbd_ep(fn, 0x01U), 0x02U);
  pbl_test_assert_eq(pbl_usbd_ep(fn, 0x82U), 0x85U);
  pbl_test_assert_eq(pbl_usbd_ep(fn, 0x02U), 0x03U);
  pbl_test_assert_eq(pbl_usbd_ep(fn, 0x83U), 0x86U);
}

PBL_TEST(usbd_endpoint_masks, config_desc) {
  const uint8_t expected[] = {0x81U, 0x02U, 0x85U, 0x03U, 0x86U};
  uint32_t len = (uint32_t)prv_get_descriptor(PBL_USB_DESC_CONFIGURATION, 0U);
  uint32_t i = 0U;
  size_t seen = 0U;

  pbl_test_assert_eq(len, sizeof(struct pbl_usb_desc_config) + sizeof(s_desc));
  while (i < len) {
    pbl_test_assert(s_in[i] != 0U);
    if (s_in[i + 1U] == PBL_USB_DESC_ENDPOINT) {
      pbl_test_assert(seen < PBL_ARRAY_SIZE(expected));
      pbl_test_assert_eq(s_in[i + 2U], expected[seen]);
      seen++;
    }
    i += s_in[i];
  }
  pbl_test_assert_eq(seen, PBL_ARRAY_SIZE(expected));
}
