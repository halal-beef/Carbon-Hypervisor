/* SPDX-License-Identifier: GPL-2.0-only */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "transport.h"
static unsigned flushed;
void debug_usb_flush_uart(bool tx, bool rx) { flushed |= tx | rx << 1; }
int main(void)
{
  debug_uart_reset();
  assert(debug_uart_read(5) == 0x60);
  debug_uart_write(3, 0x83);
  debug_uart_write(0, 0x34); debug_uart_write(1, 0x12);
  assert(debug_uart_read(0)==0x34 && debug_uart_read(1)==0x12);
  assert(debug_queue_count(&debug_channels[DEBUG_UART].tx)==0);
  debug_uart_write(3,3);
  debug_uart_write(7,0xa5); assert(debug_uart_read(7)==0xa5);
  debug_uart_write(4,0x1f); assert(debug_uart_read(6)==0xf0);
  debug_uart_write(0,0x62); assert(debug_uart_read(5)&1); assert(debug_uart_read(0)==0x62);
  debug_uart_write(4,0);
  for (unsigned i=0;i<DEBUG_QUEUE_SIZE-1;i++) debug_uart_write(0,i);
  assert(!(debug_uart_read(5)&0x60));
  uint8_t b;
  for (unsigned i=0;i<DEBUG_QUEUE_SIZE-1;i++) {
    assert(debug_queue_get(&debug_channels[DEBUG_UART].tx,&b)); assert(b==(uint8_t)i);
  }
  assert(debug_uart_read(5)==0x60);
  debug_uart_receive_break(); assert((debug_uart_read(5)&0x11)==0x11);
  assert(!(debug_uart_read(5)&0x10)); assert(debug_uart_read(0)==0);
  debug_uart_write(0,0x55); debug_queue_put(&debug_channels[DEBUG_UART].rx,0x66);
  debug_uart_write(2,7); assert(flushed==3);
  assert(!debug_queue_count(&debug_channels[DEBUG_UART].tx));
  assert(!debug_queue_count(&debug_channels[DEBUG_UART].rx));
  debug_uart_write(1,2); assert((debug_uart_read(2)&0xf)==2);
  assert((debug_uart_read(2)&0xf)==1);
  assert(debug_queue_count(&debug_channels[DEBUG_DIAGNOSTIC].tx)==0);
  puts("PASS: UART registers, divisor, loopback, bounded queues, break, FIFO reset and stream isolation");
}
