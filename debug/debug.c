/* SPDX-License-Identifier: GPL-2.0-only */
#include <carbon_debug.h>
#include <memory.h>
#include <platform.h>
#ifdef CARBON_USB_UART
#include "transport.h"
/* EL2 runs with its stage-1 MMU off. Exclusive/atomic RMW on the resulting
 * Device memory attributes is unsuitable for a portable inter-core lock.
 * Lamport's bakery lock uses only aligned single-copy loads/stores and
 * explicit barriers; each CPU writes only its own slot. EL2 IRQs stay masked.
 */
static struct {
  volatile uint32_t choosing;
  volatile uint32_t ticket;
} slots[8];
static volatile uint32_t active;
static bool initialized;

static void barrier(void) { __asm__ volatile("dsb sy" ::: "memory"); }
static unsigned cpu_index(void)
{
  uint64_t mpidr, *ids;
  uint8_t count;
  __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
  mpidr &= 0xff00ffffffULL;
  platform_get_mpidr(&ids, &count);
  for (unsigned i = 0; i < count && i < 8; i++) if (ids[i] == mpidr) return i;
  return 8;
}

static bool acquire(bool blocking)
{
  unsigned me = cpu_index();
  if (me == 8) return false;
retry:
  slots[me].choosing = 1;
  barrier();
  uint32_t max = 0;
  for (unsigned i = 0; i < 8; i++) {
    uint32_t t = slots[i].ticket;
    if (t > max) max = t;
  }
  /* Allow outstanding tickets to drain before wrap. Never wait while our
   * choosing flag is set, since existing holders may be waiting on it. */
  if (max >= 0xfffffffeU) {
    slots[me].choosing = 0;
    barrier();
    if (!blocking) return false;
    __asm__ volatile("yield");
    goto retry;
  }
  uint32_t mine = max + 1;
  slots[me].ticket = mine;
  barrier();
  slots[me].choosing = 0;
  barrier();
  for (unsigned i = 0; i < 8; i++) {
    if (i == me) continue;
    for (;;) {
      barrier();
      if (!slots[i].choosing) {
        uint32_t theirs = slots[i].ticket;
        if (!theirs || theirs > mine || (theirs == mine && i > me)) break;
      }
      if (!blocking) {
        slots[me].ticket = 0;
        barrier();
        return false;
      }
      __asm__ volatile("yield");
    }
  }
  barrier();
  return true;
}

static void release(void)
{
  barrier();
  slots[cpu_index()].ticket = 0;
  barrier();
}

void carbon_debug_attach(void)
{
  if (active) { barrier(); debug_s2_enable(); }
}

void carbon_debug_poll(void)
{
  if (!active || !acquire(false)) return;
  debug_usb_poll();
  release();
}

void carbon_debug_log(const char *text)
{
  if (!acquire(true)) return;
  while (*text) debug_queue_put(&debug_channels[DEBUG_DIAGNOSTIC].tx, *text++);
  if (active) debug_usb_poll();
  release();
}

static bool mmio(uint64_t ipa, bool write, unsigned size, uint64_t *value)
{
  if (ipa >= CARBON_DEBUG_UART_BASE && ipa < CARBON_DEBUG_UART_BASE + 4096) {
    unsigned offset = ipa - CARBON_DEBUG_UART_BASE;
    if ((size != 1 && size != 4) || offset % 4 || offset / 4 >= 8) {
      if (!write) *value = 0;
      return true;
    }
    if (!acquire(true)) return false;
    debug_usb_poll();
    if (write) debug_uart_write(offset / 4, *value);
    else *value = debug_uart_read(offset / 4);
    debug_usb_poll();
    release();
    return true;
  }
  if ((ipa >= 0x13600000 && ipa < 0x13610000) ||
      (ipa >= 0x135d0000 && ipa < 0x135d1000)) {
    /* Exclusively owned: no EL1 driver may reset the debug transport. */
    if (!write) *value = 0;
    return true;
  }
  if ((ipa >= 0x12302000 && ipa < 0x12303000) ||
      (ipa >= 0x13402000 && ipa < 0x13403000) ||
      (ipa >= 0x11c80000 && ipa < 0x11c81000)) {
    if (size != 4 || (ipa & 3)) return false;
    carbon_debug_poll();
    if (write) {
      uint32_t v = *value;
      if (ipa == 0x11c80674) v |= 1;
      if (ipa == 0x1340200c || ipa == 0x13402068 ||
          ipa == 0x13402074 || ipa == 0x13402078) v |= 1U << 21;
      writel(v, ipa);
    } else *value = readl(ipa);
    return true;
  }
  return false;
}

bool carbon_debug_sync(uint64_t *regs, uint64_t esr)
{
  uint64_t far, hpfar, value;
  unsigned ec = esr >> 26;
  if (!active) return false;
  if (ec == 1 && !(esr & 1)) { carbon_debug_poll(); return true; }
  /* Only syndrome-described AArch64 scalar MMIO accesses. Do not swallow
   * page-table walk faults, cache maintenance, alignment or unrelated aborts. */
  if (ec != 0x24 || !(esr & (1U << 24)) || !(esr & (1U << 25)) ||
      (esr & ((1U << 10) | (1U << 8) | (1U << 7))) ||
      ((esr & 0x3c) != 4)) return false;
  __asm__ volatile("mrs %0, far_el2; mrs %1, hpfar_el2" : "=r"(far), "=r"(hpfar));
  uint64_t ipa = ((hpfar & 0xfffffffff0ULL) << 8) | (far & 4095);
  unsigned size = 1U << ((esr >> 22) & 3);
  unsigned reg = (esr >> 16) & 31;
  bool write = (esr & (1U << 6)) != 0;
  value = reg == 31 ? 0 : regs[reg];
  if ((ipa & (size - 1)) || !mmio(ipa, write, size, &value)) return false;
  if (!write && reg != 31) {
    if (esr & (1U << 21)) value = (uint64_t)((int64_t)(value << (64 - 8 * size)) >> (64 - 8 * size));
    if (!(esr & (1U << 15))) value = (uint32_t)value;
    regs[reg] = value;
  }
  return true;
}
#endif

bool carbon_debug_smc(uint64_t *regs)
{
  uint32_t id = regs[0];
  if (id < CARBON_DEBUG_QUERY || id > CARBON_DEBUG_USB_STATS) return false;
#ifdef CARBON_USB_UART
  if (id == CARBON_DEBUG_QUERY) {
    regs[0] = CARBON_DEBUG_VERSION;
    regs[1] = 1 | CARBON_DEBUG_CAP_USB_STATS | (active ? 2 : 0);
    regs[2] = CARBON_DEBUG_UART_BASE;
    regs[3] = CARBON_DEBUG_UART_STRIDE;
    return true;
  }
  if (id == CARBON_DEBUG_ATTACH) {
    carbon_debug_attach(); regs[0] = active ? 0 : -1ULL; return true;
  }
  if (!acquire(true)) { regs[0] = -1ULL; return true; }
  regs[0] = 0;
  if (id == CARBON_DEBUG_START) {
    if (!initialized) {
      debug_uart_reset();
      debug_s2_build();
      initialized = true;
    }
    if (!active && debug_usb_start() != 0) regs[0] = -1ULL;
    else { barrier(); active = 1; barrier(); }
  } else if (id == CARBON_DEBUG_USB_STATS) {
    if (active) debug_usb_poll();
    debug_usb_stats(regs);
  } else if (!active) regs[0] = -1ULL;
  else {
    debug_usb_poll();
    if (id == CARBON_DEBUG_LOG || id == CARBON_DEBUG_UART_WRITE) {
      struct debug_queue *q = &debug_channels[id == CARBON_DEBUG_LOG ? DEBUG_DIAGNOSTIC : DEBUG_UART].tx;
      unsigned n = regs[2] > 8 ? 8 : regs[2];
      while (regs[0] < n && debug_queue_put(q, regs[1] >> (8 * regs[0]))) regs[0]++;
    } else if (id == CARBON_DEBUG_UART_READ) {
      uint64_t packed = 0; uint8_t byte;
      unsigned limit = regs[1] > 8 ? 8 : regs[1];
      while (regs[0] < limit && debug_queue_get(&debug_channels[DEBUG_UART].rx, &byte)) {
        packed |= (uint64_t)byte << (8 * regs[0]); regs[0]++;
      }
      regs[1] = packed;
    } else if (id == CARBON_DEBUG_UART_STATUS) {
      regs[0] = debug_uart_read(5);
    }
    debug_usb_poll();
  }
  release();
  if (id == CARBON_DEBUG_START && active) debug_s2_enable();
#else
  regs[0] = -1ULL;
#endif
  return true;
}
