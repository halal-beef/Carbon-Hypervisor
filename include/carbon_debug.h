/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CARBON_DEBUG_H
#define CARBON_DEBUG_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Private SMCCC interface. No guest pointers cross this interface. */
#define CARBON_DEBUG_QUERY      0xc200ca00U
#define CARBON_DEBUG_START      0xc200ca01U
#define CARBON_DEBUG_ATTACH     0xc200ca02U
#define CARBON_DEBUG_POLL       0xc200ca03U
#define CARBON_DEBUG_LOG        0xc200ca04U
#define CARBON_DEBUG_UART_WRITE 0xc200ca05U
#define CARBON_DEBUG_UART_READ  0xc200ca06U
#define CARBON_DEBUG_UART_STATUS 0xc200ca07U
#define CARBON_DEBUG_USB_STATS   0xc200ca08U
#define CARBON_DEBUG_CAP_USB_STATS 4U
#define CARBON_DEBUG_VERSION    0x00010000U
#define CARBON_DEBUG_UART_BASE  0x1fff0000UL
#define CARBON_DEBUG_UART_SIZE  0x1000UL
#define CARBON_DEBUG_UART_STRIDE 4

bool carbon_debug_smc(uint64_t *regs);
#ifdef CARBON_USB_UART
bool carbon_debug_sync(uint64_t *regs, uint64_t esr);
void carbon_debug_attach(void);
void carbon_debug_poll(void);
void carbon_debug_log(const char *text);
#endif
#endif
