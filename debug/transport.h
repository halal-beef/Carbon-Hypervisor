/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CARBON_DEBUG_TRANSPORT_H
#define CARBON_DEBUG_TRANSPORT_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DEBUG_QUEUE_SIZE 4096U
/* Separate streams: never insert diagnostic text into the KD byte stream. */
enum debug_channel { DEBUG_DIAGNOSTIC, DEBUG_UART, DEBUG_CHANNELS };
struct debug_queue {
  uint8_t bytes[DEBUG_QUEUE_SIZE];
  unsigned head, tail;
};
struct debug_channel_state {
  struct debug_queue tx, rx;
};
extern struct debug_channel_state debug_channels[DEBUG_CHANNELS];
unsigned debug_queue_count(const struct debug_queue *q);
unsigned debug_queue_space(const struct debug_queue *q);
bool debug_queue_put(struct debug_queue *q, uint8_t value);
bool debug_queue_get(struct debug_queue *q, uint8_t *value);
void debug_queue_clear(struct debug_queue *q);
void debug_uart_reset(void);
uint8_t debug_uart_read(unsigned reg);
void debug_uart_write(unsigned reg, uint8_t value);
void debug_uart_receive_break(void);
int debug_usb_start(void);
void debug_usb_poll(void);
void debug_usb_stats(uint64_t *regs);
void debug_usb_flush_uart(bool tx, bool rx);
void debug_delay_us(unsigned us);
void debug_s2_build(void);
void debug_s2_enable(void);
uint64_t debug_s2_lookup(uint64_t ipa);
#endif
