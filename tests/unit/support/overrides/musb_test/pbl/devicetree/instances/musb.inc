/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

// The SF32LB52 MUSB instance for the driver unit test; MMIO is intercepted by test_musb.c.
PBL_UDC_MUSB_DEFINE(test_usbc, "usbc", 0x50047000UL, 92, MUSB_SIFLI_LB52, PBL_CLK(nullptr, 0),
                    nullptr, 0x5000b000UL, 512U, 0xe3U, 0x1fU, nullptr,
                    PBL_CLK_ASSIGNED(PBL_CLK(nullptr, 0), PBL_CLK(nullptr, 0), 0U));

const struct pbl_udc *test_musb_udc(void) {
  return &test_usbc_inst.udc;
}

const struct pbl_udc_ops *test_musb_ops(void) {
  return &s_ops;
}

void test_musb_isr(void) {
  prv_isr(&test_usbc_inst);
}

void test_musb_reset(void) {
  test_usbc_musb_state = (struct pbl_udc_musb_state){0};
  test_usbc_udc_state = (struct pbl_udc_state){0};
}
