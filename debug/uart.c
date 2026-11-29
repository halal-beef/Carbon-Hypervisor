/* SPDX-License-Identifier: GPL-2.0-only */
#include "transport.h"

struct debug_channel_state debug_channels[DEBUG_CHANNELS];
static struct {
  uint8_t ier, lcr, mcr, scr, dll, dlm, fcr;
  uint8_t errors;
  bool thre_interrupt;
} uart;

unsigned debug_queue_count(const struct debug_queue *q)
{
  return (q->head - q->tail) & (DEBUG_QUEUE_SIZE - 1);
}

unsigned debug_queue_space(const struct debug_queue *q)
{
  return DEBUG_QUEUE_SIZE - 1 - debug_queue_count(q);
}

bool debug_queue_put(struct debug_queue *q, uint8_t value)
{
  if (!debug_queue_space(q)) return false;
  q->bytes[q->head] = value;
  q->head = (q->head + 1) & (DEBUG_QUEUE_SIZE - 1);
  return true;
}

bool debug_queue_get(struct debug_queue *q, uint8_t *value)
{
  if (!debug_queue_count(q)) return false;
  *value = q->bytes[q->tail];
  q->tail = (q->tail + 1) & (DEBUG_QUEUE_SIZE - 1);
  return true;
}

void debug_queue_clear(struct debug_queue *q)
{
  q->head = q->tail = 0;
}

void debug_uart_reset(void)
{
  uart.ier = uart.lcr = uart.mcr = uart.scr = uart.dlm = uart.fcr = 0;
  uart.dll = 1;
  uart.errors = 0;
  uart.thre_interrupt = true;
  debug_queue_clear(&debug_channels[DEBUG_UART].tx);
  debug_queue_clear(&debug_channels[DEBUG_UART].rx);
}

void debug_uart_receive_break(void)
{
  uart.errors |= 0x10; /* LSR.BI, consumed by a subsequent LSR read. */
  if (!debug_queue_put(&debug_channels[DEBUG_UART].rx, 0)) uart.errors |= 2;
}

uint8_t debug_uart_read(unsigned reg)
{
  struct debug_channel_state *ch = &debug_channels[DEBUG_UART];
  uint8_t value = 0;
  bool empty = debug_queue_count(&ch->tx) == 0;
  switch (reg) {
    case 0:
      if (uart.lcr & 0x80) return uart.dll;
      debug_queue_get(&ch->rx, &value);
      return value;
    case 1: return (uart.lcr & 0x80) ? uart.dlm : uart.ier;
    case 2:
      value = (uart.fcr & 1) ? 0xc0 : 0;
      if ((uart.ier & 4) && uart.errors) return value | 6;
      if ((uart.ier & 1) && debug_queue_count(&ch->rx)) return value | 4;
      if ((uart.ier & 2) && uart.thre_interrupt && debug_queue_space(&ch->tx)) {
        uart.thre_interrupt = false;
        return value | 2;
      }
      return value | 1;
    case 3: return uart.lcr;
    case 4: return uart.mcr;
    case 5:
      value = uart.errors;
      uart.errors = 0;
      if (debug_queue_count(&ch->rx)) value |= 1;
      if (debug_queue_space(&ch->tx)) value |= 0x20;
      if (empty) value |= 0x40;
      return value;
    case 6:
      /* Loopback maps RTS/DTR/OUT1/OUT2 to CTS/DSR/RI/DCD. */
      if (uart.mcr & 0x10)
        return ((uart.mcr & 2) << 3) | ((uart.mcr & 1) << 5) |
               ((uart.mcr & 4) << 4) | ((uart.mcr & 8) << 4);
      return 0xb0; /* CTS, DSR and DCD; USB CDC DTR is not a KD prerequisite. */
    case 7: return uart.scr;
    default: return 0;
  }
}

void debug_uart_write(unsigned reg, uint8_t value)
{
  struct debug_channel_state *ch = &debug_channels[DEBUG_UART];
  switch (reg) {
    case 0:
      if (uart.lcr & 0x80) { uart.dll = value; break; }
      if (uart.mcr & 0x10) {
        if (!debug_queue_put(&ch->rx, value)) uart.errors |= 2;
      } else {
        /* A well-behaved polled UART user observes LSR.THRE first. */
        debug_queue_put(&ch->tx, value);
      }
      uart.thre_interrupt = true;
      break;
    case 1:
      if (uart.lcr & 0x80) uart.dlm = value;
      else { uart.ier = value & 0xf; uart.thre_interrupt = true; }
      break;
    case 2:
      uart.fcr = value & 0xc9;
      debug_usb_flush_uart((value & 4) != 0, (value & 2) != 0);
      if (value & 2) debug_queue_clear(&ch->rx);
      if (value & 4) {
        debug_queue_clear(&ch->tx);
        uart.thre_interrupt = true;
      }
      break;
    case 3: uart.lcr = value; break;
    case 4: uart.mcr = value & 0x1f; break;
    case 7: uart.scr = value; break;
  }
}
