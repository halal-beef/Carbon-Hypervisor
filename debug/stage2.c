/* SPDX-License-Identifier: GPL-2.0-only */
#include <carbon_debug.h>
#include "transport.h"

/* 4 KiB granule, level-1 root, 39-bit IPA. Keep ordinary guest mappings
 * identity mapped, including DRAM above 4 GiB. Stage-1 Device attributes
 * remain Device when combined with these normal-WB stage-2 attributes. */
#define S2_BLOCK (1ULL | (0xfULL << 2) | (3ULL << 6) | (3ULL << 8) | (1ULL << 10))
#define S2_TABLE 3ULL
#define PAGE_MASK 0x0000fffffffff000ULL
#define MAX_SPLIT 8
static uint64_t root[512] __attribute__((aligned(4096)));
static uint64_t low[512] __attribute__((aligned(4096)));
static uint64_t leaves[MAX_SPLIT][512] __attribute__((aligned(4096)));
static unsigned used;

static uint64_t *split(uint64_t address)
{
  unsigned i = (address >> 21) & 511;
  uint64_t *page;
  if ((low[i] & 3) == S2_TABLE) return (uint64_t *)(uintptr_t)(low[i] & PAGE_MASK);
  if (used == MAX_SPLIT) return 0;
  page = leaves[used++];
  for (unsigned j = 0; j < 512; j++)
    page[j] = ((uint64_t)i << 21) | ((uint64_t)j << 12) | S2_BLOCK | 2;
  low[i] = (uint64_t)(uintptr_t)page | S2_TABLE;
  return page;
}

static void trap_page(uint64_t address)
{
  uint64_t *page = split(address);
  if (page) page[(address >> 12) & 511] = 0;
}

void debug_s2_build(void)
{
  used = 0;
  for (unsigned i = 0; i < 512; i++) {
    root[i] = ((uint64_t)i << 30) | S2_BLOCK;
    low[i] = ((uint64_t)i << 21) | S2_BLOCK;
  }
  root[0] = (uint64_t)(uintptr_t)low | S2_TABLE;
  trap_page(CARBON_DEBUG_UART_BASE);
  /* Poll USB on guest IAR/EOIR accesses, without acknowledging interrupts
   * ourselves or routing physical IRQs away from the existing guest GIC. */
  trap_page(0x12302000);
  for (uint64_t p = 0x13600000; p < 0x13610000; p += 4096) trap_page(p);
  trap_page(0x135d0000);
  /* Retain the USB-specific clock gates and PHY isolation bit. Other
   * registers on these shared pages continue to reach physical hardware. */
  trap_page(0x13402000);
  trap_page(0x11c80000);
  __asm__ volatile("dsb sy" ::: "memory");
  /* Walks see the tables even if EL2 was entered with a cacheable mapping. */
  for (uintptr_t p = (uintptr_t)root; p < (uintptr_t)root + sizeof(root); p += 64)
    __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
  for (uintptr_t p = (uintptr_t)low; p < (uintptr_t)low + sizeof(low); p += 64)
    __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
  for (uintptr_t p = (uintptr_t)leaves; p < (uintptr_t)leaves + sizeof(leaves); p += 64)
    __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
  __asm__ volatile("dsb sy" ::: "memory");
}

void debug_s2_enable(void)
{
  uint64_t range, hcr;
  __asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(range));
  range &= 15;
  if (range > 5) range = 5;
  uint64_t vtcr = (1ULL << 31) | (range << 16) | (3 << 12) | (1 << 10) |
                  (1 << 8) | (1 << 6) | 25;
  uint64_t vttbr = (uintptr_t)root;
  __asm__ volatile("dsb sy; msr vtcr_el2, %0; msr vttbr_el2, %1; isb; "
                   "tlbi vmalls12e1is; dsb sy; isb" :: "r"(vtcr), "r"(vttbr) : "memory");
  __asm__ volatile("mrs %0, hcr_el2" : "=r"(hcr));
  hcr |= 1 | (1 << 13); /* VM, TWI. Existing IRQ/FIQ routing is unchanged. */
  __asm__ volatile("msr hcr_el2, %0; isb" :: "r"(hcr) : "memory");
}

/* Kept externally visible for the isolated ARM translation fixture. */
uint64_t debug_s2_lookup(uint64_t ipa)
{
  if (ipa >= (1ULL << 39)) return 0;
  if (ipa >> 30) return root[ipa >> 30];
  uint64_t d = low[(ipa >> 21) & 511];
  if ((d & 3) == 3) return ((uint64_t *)(uintptr_t)(d & PAGE_MASK))[(ipa >> 12) & 511];
  return d;
}
