/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stdint.h>

uint8_t test_mmio_readb(uintptr_t addr);
uint16_t test_mmio_readw(uintptr_t addr);
uint32_t test_mmio_readl(uintptr_t addr);
void test_mmio_writeb(uint8_t val, uintptr_t addr);
void test_mmio_writew(uint16_t val, uintptr_t addr);
void test_mmio_writel(uint32_t val, uintptr_t addr);

static inline uint8_t arch_readb(uintptr_t addr) {
  return test_mmio_readb(addr);
}

static inline uint16_t arch_readw(uintptr_t addr) {
  return test_mmio_readw(addr);
}

static inline uint32_t arch_readl(uintptr_t addr) {
  return test_mmio_readl(addr);
}

static inline void arch_writeb(uint8_t val, uintptr_t addr) {
  test_mmio_writeb(val, addr);
}

static inline void arch_writew(uint16_t val, uintptr_t addr) {
  test_mmio_writew(val, addr);
}

static inline void arch_writel(uint32_t val, uintptr_t addr) {
  test_mmio_writel(val, addr);
}
