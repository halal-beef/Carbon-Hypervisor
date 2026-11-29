/* SPDX-License-Identifier: GPL-2.0-only */
/* Exclusive, polling DWC3 USB2 gadget. It has no UEFI/OS dependencies.
 * Two CDC ACM functions keep Carbon logs separate from the binary KD stream.
 * Platform sequencing follows S5E7885Pkg/Library/PlatformUsbfnLib; endpoint
 * commands and EP0 phases follow SamsungPkg/Drivers/UsbfnDwc3Dxe. */
#include <memory.h>
#include "transport.h"
#include "dwc3_regs.h"

#define USB_BASE 0x13600000UL
#define PHY_BASE 0x135d0000UL
#define CMU_BASE 0x13400000UL
#define EP_COUNT 10
#define EVENT_SIZE 4096
#define MAX_PACKET 512
#define R(r) readl(USB_BASE + (r))
#define W(r,v) writel((v), USB_BASE + (r))

struct debug_trb {
  uint64_t buffer;
  volatile uint32_t size, control;
  uint8_t pad[48];
} __attribute__((aligned(64)));
struct endpoint {
  struct debug_trb trb;
  uint8_t data[MAX_PACKET] __attribute__((aligned(64)));
  unsigned length, resource, kind;
  bool busy, halted;
};
static struct endpoint ep[EP_COUNT] __attribute__((aligned(64)));
static uint32_t events[EVENT_SIZE / 4] __attribute__((aligned(64)));
static unsigned event_pos, packet_size, configuration;
static bool running, failed;
static unsigned control_phase, control_length, control_channel;
static bool control_three, control_in;
static bool notify[DEBUG_CHANNELS];
static uint8_t line_coding[DEBUG_CHANNELS][7];
static uint64_t poll_count, event_count, last_setup;
static uint32_t last_event, last_command, last_result, failure_code;
static uint32_t last_ep0_trb;
static const unsigned out_ep[DEBUG_CHANNELS] = {4, 8};
static const unsigned in_ep[DEBUG_CHANNELS] = {5, 9};
static const unsigned notify_ep[DEBUG_CHANNELS] = {3, 7};

enum { CTRL_SETUP, CTRL_IN, CTRL_OUT, CTRL_STATUS };

static void copy(void *target, const void *source, unsigned count)
{
  uint8_t *d = target; const uint8_t *s = source;
  while (count--) *d++ = *s++;
}
static void zero(void *target, unsigned count)
{
  uint8_t *d = target;
  while (count--) *d++ = 0;
}
static void clean(const void *buffer, unsigned size)
{
  uintptr_t first = (uintptr_t)buffer & ~63UL;
  for (uintptr_t p = first; p < (uintptr_t)buffer + size; p += 64)
    __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
  __asm__ volatile("dsb sy" ::: "memory");
}
static void invalidate(const void *buffer, unsigned size)
{
  __asm__ volatile("dsb sy" ::: "memory");
  for (uintptr_t p = (uintptr_t)buffer & ~63UL; p < (uintptr_t)buffer + size; p += 64)
    __asm__ volatile("dc ivac, %0" :: "r"(p) : "memory");
  __asm__ volatile("dsb sy" ::: "memory");
}

void debug_delay_us(unsigned us)
{
  uint64_t start, now, freq;
  __asm__ volatile("mrs %0, cntpct_el0; mrs %1, cntfrq_el0" : "=r"(start), "=r"(freq));
  uint64_t ticks = (freq * us + 999999) / 1000000;
  do { __asm__ volatile("mrs %0, cntpct_el0" : "=r"(now)); } while (now - start < ticks);
}
static bool wait_clear(unsigned reg, uint32_t mask, unsigned timeout)
{
  while (timeout--) {
    if (!(R(reg) & mask)) return true;
    debug_delay_us(1);
  }
  return false;
}
/* STARTTRANSFER status rejection may be transient after ENDTRANSFER/reset.
 * A command timeout is always fatal: never overwrite a command still active. */
static bool command_try(unsigned n, uint32_t cmd, uint32_t p0, uint32_t p1,
                        uint32_t p2, bool fatal_status)
{
  if (n >= EP_COUNT || failed) return false;
  unsigned base = DWC3_DEP_BASE(n);
  last_command = (n << 24) | (cmd & 0xffffff);
  W(base + DWC3_DEPCMDPAR0, p0);
  W(base + DWC3_DEPCMDPAR1, p1);
  W(base + DWC3_DEPCMDPAR2, p2);
  W(base + DWC3_DEPCMD, cmd | DWC3_DEPCMD_CMDACT);
  bool complete = wait_clear(base + DWC3_DEPCMD, DWC3_DEPCMD_CMDACT, 2000);
  last_result = R(base + DWC3_DEPCMD);
  if (!complete) {
    failure_code = 1;
    failed = true;
    return false;
  }
  if (DWC3_DEPCMD_STATUS(last_result)) {
    if (fatal_status) { failure_code = 2; failed = true; }
    return false;
  }
  return true;
}
static bool command(unsigned n, uint32_t cmd, uint32_t p0, uint32_t p1, uint32_t p2)
{
  return command_try(n, cmd, p0, p1, p2, true);
}
static bool configure(unsigned n, unsigned type, unsigned maxpacket, bool modify)
{
  uint32_t p0 = DWC3_DEPCFG_EP_TYPE(type) | DWC3_DEPCFG_MAX_PACKET_SIZE(maxpacket);
  if (n & 1) p0 |= DWC3_DEPCFG_FIFO_NUMBER(n >> 1);
  if (modify) p0 |= DWC3_DEPCFG_ACTION_MODIFY;
  uint32_t p1 = DWC3_DEPCFG_EP_NUMBER(n) | DWC3_DEPCFG_XFER_COMPLETE_EN;
  if (type == DWC3_DEPCMD_TYPE_CONTROL) p1 |= DWC3_DEPCFG_XFER_NOT_READY_EN;
  if (type == DWC3_DEPCMD_TYPE_INTR) p1 |= DWC3_DEPCFG_BINTERVAL_M1(8);
  return command(n, DWC3_DEPCMD_SETEPCONFIG, p0, p1, 0);
}
static bool submit(unsigned n, unsigned length, uint32_t kind)
{
  struct endpoint *e = &ep[n];
  if (e->busy || e->halted || length > MAX_PACKET || failed) return false;
  uint64_t address = (uintptr_t)&e->trb;
  /* Match the tablet's working Dwc3StartTransfer: bounded retries, fresh
   * TRB ownership each time, and no invented transfer-resource index. */
  for (unsigned attempt = 0; attempt < 3; attempt++) {
    if (attempt) debug_delay_us(200);
    e->trb.buffer = (uintptr_t)e->data;
    e->trb.size = length;
    e->trb.control = kind | DWC3_TRB_CTRL_IOC | DWC3_TRB_CTRL_LST |
                     DWC3_TRB_CTRL_ISP_IMI | DWC3_TRB_CTRL_HWO;
    clean(e->data, MAX_PACKET);
    clean(&e->trb, sizeof(e->trb));
    if (command_try(n, DWC3_DEPCMD_STARTTRANSFER, address >> 32, address, 0, false)) {
      e->resource = DWC3_DEPCMD_GET_RSC_IDX(last_result);
      e->length = length;
      e->kind = kind;
      e->busy = true;
      return true;
    }
    if (failed) return false; /* CMDACT timeout: do not retry. */
  }
  failure_code = 2;
  failed = true;
  return false;
}
static void cancel(unsigned n)
{
  struct endpoint *e = &ep[n];
  if (e->busy && e->resource) {
    if (!command(n, DWC3_DEPCMD_ENDTRANSFER | DWC3_DEPCMD_HIPRI_FORCERM |
                    DWC3_DEPCMD_CMDIOC | DWC3_DEPCMD_PARAM(e->resource), 0, 0, 0))
      return;
    /* CMDACT clearing is not sufficient for immediate resource reuse.
     * UsbfnDwc3Dxe and the platform kernel both request command completion
     * and allow 100 us for the endpoint state machine to settle. */
    debug_delay_us(100);
  }
  e->busy = false;
  e->resource = 0;
  e->trb.control = 0;
  clean(&e->trb, sizeof(e->trb));
}

void debug_usb_flush_uart(bool tx, bool rx)
{
  if (!running) return;
  if (tx) cancel(in_ep[DEBUG_UART]);
  if (rx) cancel(out_ep[DEBUG_UART]);
}
static void setup_arm(void)
{
  control_phase = CTRL_SETUP;
  cancel(0); cancel(1);
  submit(0, 8, DWC3_TRBCTL_CONTROL_SETUP);
}
static void stall_control(void)
{
  cancel(0); cancel(1);
  command(0, DWC3_DEPCMD_SETSTALL, 0, 0, 0);
  /* DWC3 clears a control endpoint's stall on the next SETUP. */
  setup_arm();
}
static void status_arm(unsigned n)
{
  if (ep[n].busy) return;
  control_phase = CTRL_STATUS;
  submit(n, 0, control_three ? DWC3_TRBCTL_CONTROL_STATUS3 : DWC3_TRBCTL_CONTROL_STATUS2);
}

static void phy_update(unsigned offset, uint32_t clear, uint32_t set)
{
  uintptr_t address = PHY_BASE + offset;
  writel((readl(address) & ~clear) | set, address);
}
static bool phy_start(void)
{
  /* Preserve unrelated clock/PHY registers. 26 MHz input, PLL_USB 50 MHz. */
  uintptr_t pll = CMU_BASE + 0x1a0;
  uint32_t value = readl(pll);
  uint32_t pms = (400U << 16) | (13U << 8) | 4;
  uint32_t mask = (0x1ffU << 16) | (0x3fU << 8) | 7;
  if ((value & mask) != pms || !(value & BIT31) || !(value & BIT4)) {
    writel(value & ~BIT4, pll);
    writel(13 * 150, CMU_BASE);
    value = (value & ~(mask | BIT4)) | pms | BIT31;
    writel(value, pll);
    unsigned timeout;
    for (timeout = 0; timeout < 2000 && !(readl(pll) & BIT29); timeout++) debug_delay_us(10);
    if (timeout == 2000) return false;
    writel(value | BIT4, pll);
  }
  const unsigned gates[] = {0x200c, 0x2068, 0x2074, 0x2078};
  for (unsigned i = 0; i < 4; i++) writel(readl(CMU_BASE + gates[i]) | BIT21, CMU_BASE + gates[i]);
  value = readl(PHY_BASE);
  if (!value || value == 0xffffffff) return false;
  bool superspeed = (readl(PHY_BASE + 8) & 0xf0000) != 0;
  phy_update(4, 0, BIT8);
  phy_update(0x20, 0, BIT3 | (superspeed ? BIT13 | BIT12 | BIT2 : 0));
  phy_update(0x50, 15, 0);
  phy_update(0x54, 0, BIT9 | BIT8);
  phy_update(4, 0, 0xf0);
  phy_update(0x50, 0, BIT5 | BIT4);
  phy_update(0x54, 0, BIT13 | BIT12);
  phy_update(0x30, 7, 7);
  phy_update(0x5c, BIT24, 0);
  debug_delay_us(10);
  phy_update(0x20, BIT3 | BIT1 | (superspeed ? BIT13 : 0), superspeed ? BIT12 : 0);
  debug_delay_us(75);
  phy_update(0x54, BIT24, 0);
  if (superspeed) { phy_update(4, BIT17, BIT16 | BIT18); phy_update(0x48, 0, BIT4); }
  writel(readl(0x11c80674) | 1, 0x11c80674);
  return true;
}

/* IAD composite: diagnostics (interfaces 0/1) and UART/KD (2/3). The IDs
 * match this platform's existing development USB function, not a new PID
 * allocation. Strings intentionally contain no device OTP or unique keys. */
static const uint8_t device_desc[] = {
  18, 1, 0, 2, 0xef, 2, 1, 64, 0xe8, 4, 0x43, 0x21, 0, 1, 1, 2, 3, 1
};
static const uint8_t qualifier[] = {10, 6, 0, 2, 0xef, 2, 1, 64, 1, 0};
static const uint8_t config_desc[] = {
  9,2,141,0,4,1,0,0x80,50,
  8,11,0,2,2,2,1,4,
  9,4,0,0,1,2,2,1,4,
  5,0x24,0,0x10,1,
  5,0x24,1,0,1,
  4,0x24,2,6,
  5,0x24,6,0,1,
  7,5,0x81,3,16,0,9,
  9,4,1,0,2,0x0a,0,0,0,
  7,5,0x02,2,0,2,0,
  7,5,0x82,2,0,2,0,
  8,11,2,2,2,2,1,5,
  9,4,2,0,1,2,2,1,5,
  5,0x24,0,0x10,1,
  5,0x24,1,0,3,
  4,0x24,2,6,
  5,0x24,6,2,3,
  7,5,0x83,3,16,0,9,
  9,4,3,0,2,0x0a,0,0,0,
  7,5,0x04,2,0,2,0,
  7,5,0x84,2,0,2,0
};
_Static_assert(sizeof(config_desc) == 141, "USB configuration length");
static unsigned string_desc(unsigned index, uint8_t *buffer)
{
  const char *s;
  switch (index) {
    case 0: buffer[0]=4; buffer[1]=3; buffer[2]=9; buffer[3]=4; return 4;
    case 1: s="Carbon"; break;
    case 2: s="Carbon USB debug"; break;
    case 3: s="7885-debug"; break;
    case 4: s="Carbon diagnostics"; break;
    case 5: s="Virtual UART / KD"; break;
    default: return 0;
  }
  unsigned size = 2;
  while (*s && size < 254) { buffer[size++]=*s++; buffer[size++]=0; }
  buffer[0]=size; buffer[1]=3;
  return size;
}
static void configure_data(unsigned value)
{
  for (unsigned n = 2; n < EP_COUNT; n++) { cancel(n); ep[n].halted = false; }
  configuration = value;
  W(DWC3_DALEPENA, 3);
  if (!value) return;
  for (unsigned ch = 0; ch < DEBUG_CHANNELS; ch++) {
    configure(notify_ep[ch], DWC3_DEPCMD_TYPE_INTR, 16, false);
    configure(out_ep[ch], DWC3_DEPCMD_TYPE_BULK, packet_size, false);
    configure(in_ep[ch], DWC3_DEPCMD_TYPE_BULK, packet_size, false);
    notify[ch] = true;
    W(DWC3_DALEPENA, R(DWC3_DALEPENA) | (1U << notify_ep[ch]) |
                     (1U << out_ep[ch]) | (1U << in_ep[ch]));
  }
}
static unsigned endpoint_number(unsigned address)
{
  return ((address & 15) << 1) | ((address >> 7) & 1);
}
static void handle_setup(void)
{
  uint8_t *s = ep[0].data, *b = ep[1].data;
  unsigned type=s[0], request=s[1], value=s[2]|s[3]<<8;
  unsigned index=s[4]|s[5]<<8, length=s[6]|s[7]<<8, size=0;
  last_setup = 0;
  for (unsigned i = 0; i < 8; i++) last_setup |= (uint64_t)s[i] << (8 * i);
  control_three = length != 0;
  control_in = (type & 0x80) != 0;
  if (type == 0x80 && request == 6) {
    switch (value >> 8) {
      case 1: copy(b, device_desc, sizeof(device_desc)); size=sizeof(device_desc); break;
      case 2: case 7:
        copy(b, config_desc, sizeof(config_desc)); size=sizeof(config_desc);
        b[1] = value >> 8;
        for (unsigned i=9; i<size; i+=b[i]) {
          if (!b[i]) { stall_control(); return; }
          if (b[i+1]==5 && b[i+3]==2) {
            unsigned mps = ((value >> 8)==7) ? (packet_size==512 ? 64 : 512) : packet_size;
            b[i+4]=mps; b[i+5]=mps>>8;
          }
        }
        break;
      case 3: size=string_desc(value & 255,b); break;
      case 6: copy(b, qualifier, sizeof(qualifier)); size=sizeof(qualifier); break;
    }
    if (!size) { stall_control(); return; }
  } else if (type==0 && request==5 && !length && value<=127) {
    W(DWC3_DCFG,(R(DWC3_DCFG)&~DWC3_DCFG_DEVADDR_MASK)|DWC3_DCFG_DEVADDR(value));
  } else if (type==0 && request==9 && !length && value<=1) {
    configure_data(value);
  } else if (type==0x80 && request==8 && length==1) {
    b[0]=configuration; size=1;
  } else if ((type==0x80 || type==0x81 || type==0x82) && request==0 && length==2) {
    b[0]=0; b[1]=0; size=2;
    if (type==0x82) {
      unsigned n=endpoint_number(index);
      if (n>=EP_COUNT) { stall_control(); return; }
      b[0]=ep[n].halted;
    }
  } else if (type==2 && (request==1 || request==3) && value==0 && !length) {
    unsigned n=endpoint_number(index);
    if (n<2 || n>=EP_COUNT) { stall_control(); return; }
    cancel(n);
    ep[n].halted = request==3;
    command(n, ep[n].halted ? DWC3_DEPCMD_SETSTALL : DWC3_DEPCMD_CLEARSTALL,0,0,0);
  } else if (type==0x81 && request==10 && index<4 && length==1) {
    b[0]=0; size=1;
  } else if (type==1 && request==11 && index<4 && !value && !length) {
    /* Only alternate setting zero is implemented. */
  } else if ((type==0x21 || type==0xa1) && (index==0 || index==2) && configuration) {
    unsigned ch=index/2;
    control_channel=ch;
    if (type==0xa1 && request==0x21 && length==7) {
      copy(b,line_coding[ch],7); size=7;
    } else if (type==0x21 && request==0x20 && length==7) {
      control_phase=CTRL_OUT; control_length=7;
      submit(0,64,DWC3_TRBCTL_CONTROL_DATA);
      return;
    } else if (type==0x21 && request==0x22 && !length) {
      notify[ch]=true;
    } else if (type==0x21 && request==0x23 && !length) {
      if (ch==DEBUG_UART && value) debug_uart_receive_break();
    } else { stall_control(); return; }
  } else { stall_control(); return; }
  if (length && control_in) {
    if (size>length) size=length;
    control_phase=CTRL_IN;
    submit(1,size,DWC3_TRBCTL_CONTROL_DATA);
  } else if (!length) {
    /* Hardware reports XferNotReady when the host starts the status phase. */
    control_phase=CTRL_STATUS;
  } else stall_control();
}
static void transfer_complete(unsigned n, unsigned event_status)
{
  struct endpoint *e=&ep[n];
  if (!e->busy) return;
  invalidate(&e->trb,sizeof(e->trb));
  /* EP0 is advanced by its control completion event, as in the platform's
   * working UsbfnDwc3Dxe driver. A bulk ring ownership test must not discard
   * a completed SETUP/status event and leave enumeration waiting forever. */
  if (n < 2) last_ep0_trb = e->trb.control;
  else if (e->trb.control & DWC3_TRB_CTRL_HWO) return;
  unsigned remaining=e->trb.size & DWC3_TRB_SIZE_MASK;
  unsigned done=remaining<=e->length ? e->length-remaining : 0;
  e->busy=false; e->resource=0;
  if (event_status & DEPEVT_STATUS_BUSERR) {
    if (n<2) stall_control();
    return;
  }
  if (!(n&1)) invalidate(e->data,MAX_PACKET);
  if (n<2) {
    if (control_phase==CTRL_SETUP) {
      /* A SETUP packet is always eight bytes. The working control driver
       * consumes the packet on the event, not a bulk-style residual count. */
      if (n!=0) { stall_control(); return; }
      handle_setup();
    } else if (control_phase==CTRL_OUT) {
      if (n!=0 || done!=control_length) { stall_control(); return; }
      copy(line_coding[control_channel],e->data,7);
      control_phase=CTRL_STATUS;
    } else if (control_phase==CTRL_IN) control_phase=CTRL_STATUS;
    else if (control_phase==CTRL_STATUS) setup_arm();
    return;
  }
  for (unsigned ch=0; ch<DEBUG_CHANNELS; ch++) {
    if (n==in_ep[ch]) {
      uint8_t discarded;
      for (unsigned i=0;i<done;i++) debug_queue_get(&debug_channels[ch].tx,&discarded);
    } else if (n==out_ep[ch]) {
      if (ch==DEBUG_UART) {
        for (unsigned i=0;i<done;i++) debug_queue_put(&debug_channels[ch].rx,e->data[i]);
      } else {
        /* Diagnostics RX is intentionally separate from guest UART RX. */
        const char *response="Carbon EL2 alive\r\n";
        for (unsigned i=0;i<done;i++) if (e->data[i]=='?') {
          for (const char *s=response;*s;s++) debug_queue_put(&debug_channels[ch].tx,*s);
        }
      }
    }
  }
}
static void configure_control(bool modify)
{
  if (!modify) {
    if (!command(0, DWC3_DEPCMD_DEPSTARTCFG, 0, 0, 0)) return;
    for (unsigned n = 0; n < EP_COUNT; n++)
      if (!command(n, DWC3_DEPCMD_SETTRANSFRESOURCE, 1, 0, 0)) return;
  }
  if (!configure(0, DWC3_DEPCMD_TYPE_CONTROL, 64, modify)) return;
  configure(1, DWC3_DEPCMD_TYPE_CONTROL, 64, modify);
}

static void handle_event(uint32_t event)
{
  if (DWC3_EVENT_IS_ENDPOINT(event)) {
    unsigned n=DWC3_DEPEVT_EPNUMBER(event), type=DWC3_DEPEVT_TYPE(event);
    if (n>=EP_COUNT) return;
    if (type==DWC3_DEPEVT_XFERCOMPLETE || type==DWC3_DEPEVT_XFERINPROGRESS)
      transfer_complete(n,DWC3_DEPEVT_STATUS(event));
    else if (type==DWC3_DEPEVT_XFERNOTREADY && n<2 && control_phase!=CTRL_SETUP) {
      if ((DWC3_DEPEVT_STATUS(event)&3)==DEPEVT_STATUS_CONTROL_STATUS)
        status_arm(control_three ? (control_in ? 0 : 1) : 1);
    }
    return;
  }
  if (DWC3_DEVT_CATEGORY(event)!=DWC3_EVENT_TYPE_DEV) return;
  switch (DWC3_DEVT_TYPE(event)) {
    case DWC3_DEVICE_EVENT_DISCONNECT:
      configure_data(0);
      cancel(0); cancel(1);
      control_phase = CTRL_SETUP;
      control_three = control_in = false;
      break;
    case DWC3_DEVICE_EVENT_RESET:
      configure_data(0);
      cancel(1);
      /* Keep an already-armed SETUP receiver across bus reset. Cancelling
       * and immediately restarting it here caused EP0 STARTTRANSFER status
       * 1 on the tablet, before CONNECT_DONE or any SETUP was processed.
       * An OUT data transfer is not a SETUP receiver and must be stopped. */
      if (ep[0].busy && ep[0].kind != DWC3_TRBCTL_CONTROL_SETUP) cancel(0);
      for (unsigned n=0;n<EP_COUNT;n++) {
        if (ep[n].halted) command(n,DWC3_DEPCMD_CLEARSTALL,0,0,0);
        ep[n].halted=false;
      }
      control_phase = CTRL_SETUP;
      control_three = control_in = false;
      W(DWC3_DCTL,R(DWC3_DCTL)&~DWC3_DCTL_TSTCTRL_MASK);
      W(DWC3_DCFG,R(DWC3_DCFG)&~DWC3_DCFG_DEVADDR_MASK);
      /* Rearm only if needed after the connection speed is established. */
      break;
    case DWC3_DEVICE_EVENT_CONNECT_DONE:
      packet_size=(R(DWC3_DSTS)&DWC3_DSTS_CONNECTSPD)==DWC3_DSTS_HIGHSPEED ? 512 : 64;
      configure_control(ep[0].busy);
      if (!failed && !ep[0].busy) setup_arm();
      break;
    case DWC3_DEVICE_EVENT_OVERFLOW:
    case DWC3_DEVICE_EVENT_ERRATIC_ERROR:
      failure_code = 4;
      failed=true;
      break;
  }
}
void debug_usb_poll(void)
{
  poll_count++;
  if (!running || failed) return;
  unsigned count=R(DWC3_GEVNTCOUNT(0))&DWC3_GEVNTCOUNT_MASK;
  if (count>EVENT_SIZE) { failure_code=3; failed=true; return; }
  /* Bounded work per trap, including while KD has stopped every guest CPU. */
  for (unsigned budget=0;count>=4 && budget<32;budget++,count-=4) {
    invalidate(&events[event_pos/4],4);
    uint32_t event=events[event_pos/4];
    event_count++;
    last_event=event;
    event_pos=(event_pos+4)%EVENT_SIZE;
    W(DWC3_GEVNTCOUNT(0),4);
    handle_event(event);
    if (failed) return;
  }
  if (!configuration) return;
  for (unsigned ch=0;ch<DEBUG_CHANNELS;ch++) {
    unsigned n=in_ep[ch]; struct debug_queue *q=&debug_channels[ch].tx;
    if (!ep[n].busy && !ep[n].halted && debug_queue_count(q)) {
      unsigned len=debug_queue_count(q);
      if (len>packet_size) len=packet_size;
      for (unsigned i=0;i<len;i++) ep[n].data[i]=q->bytes[(q->tail+i)&(DEBUG_QUEUE_SIZE-1)];
      submit(n,len,DWC3_TRBCTL_NORMAL);
    }
    n=out_ep[ch]; q=&debug_channels[ch].rx;
    if (!ep[n].busy && !ep[n].halted && (ch==DEBUG_DIAGNOSTIC || debug_queue_space(q)>=packet_size))
      submit(n,packet_size,DWC3_TRBCTL_NORMAL);
    n=notify_ep[ch];
    if (notify[ch] && !ep[n].busy && !ep[n].halted) {
      uint8_t notification[]={0xa1,0x20,0,0,ch*2,0,2,0,3,0};
      copy(ep[n].data,notification,sizeof(notification));
      if (submit(n,sizeof(notification),DWC3_TRBCTL_NORMAL)) notify[ch]=false;
    }
  }
}
int debug_usb_start(void)
{
  if (running && !failed) return 0;
  failed=false; running=false; configuration=0; packet_size=512; event_pos=0;
  poll_count=event_count=last_setup=0;
  last_event=last_command=last_result=failure_code=last_ep0_trb=0;
  zero(ep,sizeof(ep)); zero(events,sizeof(events)); clean(events,sizeof(events));
  const uint8_t coding[]={0,0xc2,1,0,0,0,8};
  for (unsigned i=0;i<DEBUG_CHANNELS;i++) { copy(line_coding[i],coding,7); notify[i]=false; }
  if (!phy_start()) return -1;
  uint32_t id=R(DWC3_GSNPSID)&DWC3_GSNPSID_MASK;
  if (id!=DWC3_GSNPSID_USB3 && id!=DWC3_GSNPSID_USB31) return -1;
  W(DWC3_DCTL,R(DWC3_DCTL)&~DWC3_DCTL_RUN_STOP);
  /* Reset an inherited ROM/UEFI controller; no transfer resources survive. */
  W(DWC3_GCTL,(R(DWC3_GCTL)&~(3<<12))|DWC3_GCTL_PRTCAPDIR(2));
  W(DWC3_GUSB2PHYCFG(0),R(DWC3_GUSB2PHYCFG(0))|DWC3_GUSB2PHYCFG_PHYSOFTRST);
  debug_delay_us(100);
  W(DWC3_GUSB2PHYCFG(0),R(DWC3_GUSB2PHYCFG(0))&~DWC3_GUSB2PHYCFG_PHYSOFTRST);
  debug_delay_us(100);
  W(DWC3_DCTL,DWC3_DCTL_CSFTRST);
  if (!wait_clear(DWC3_DCTL,DWC3_DCTL_CSFTRST,100000)) return -1;
  if (id==DWC3_GSNPSID_USB31) debug_delay_us(50000);
  W(DWC3_GUSB3PIPECTL(0),R(DWC3_GUSB3PIPECTL(0))|DWC3_GUSB3PIPECTL_SUSPHY);
  W(DWC3_GUSB2PHYCFG(0),(R(DWC3_GUSB2PHYCFG(0))&~(DWC3_GUSB2PHYCFG_USBTRDTIM_MASK|
     DWC3_GUSB2PHYCFG_SUSPHY|DWC3_GUSB2PHYCFG_ENBLSLPM|DWC3_GUSB2PHYCFG_ULPI_UTMI))|
     DWC3_GUSB2PHYCFG_PHYIF(1)|DWC3_GUSB2PHYCFG_USBTRDTIM(5));
  W(DWC3_GCTL,(R(DWC3_GCTL)&~(DWC3_GCTL_SCALEDOWN_MASK|DWC3_GCTL_DISSCRAMBLE|
     DWC3_GCTL_GBLHIBERNATIONEN|DWC3_GCTL_DSBLCLKGTNG|(3<<12)))|DWC3_GCTL_PRTCAPDIR(2));
  uintptr_t ring=(uintptr_t)events;
  W(DWC3_GEVNTADRLO(0),ring); W(DWC3_GEVNTADRHI(0),(uint64_t)ring>>32);
  W(DWC3_GEVNTSIZ(0),EVENT_SIZE|DWC3_GEVNTSIZ_INTMASK);
  W(DWC3_GEVNTCOUNT(0),R(DWC3_GEVNTCOUNT(0))&DWC3_GEVNTCOUNT_MASK);
  /* Preserve the integration's non-speed fields (including NUMP), just as
   * the working UEFI controller initialization does. */
  W(DWC3_DCFG,R(DWC3_DCFG)&~(DWC3_DCFG_SPEED_MASK|DWC3_DCFG_DEVADDR_MASK));
  W(DWC3_DALEPENA,0);
  W(DWC3_DEVTEN,DWC3_DEVTEN_DISCONNEVTEN|DWC3_DEVTEN_USBRSTEN|DWC3_DEVTEN_CONNECTDONEEN|
                 DWC3_DEVTEN_ERRTICERREN|DWC3_DEVTEN_EVNTOVERFLOWEN);
  configure_control(false);
  W(DWC3_DALEPENA,3); setup_arm();
  if (failed) return -1;
  W(DWC3_DCTL,DWC3_DCTL_RUN_STOP);
  for (unsigned i=0;i<10000;i++) {
    if (!(R(DWC3_DSTS)&DWC3_DSTS_DEVCTRLHLT)) {
      running=true;
      const char *s="Carbon: exclusive USB diagnostics ready\r\n";
      while (*s) debug_queue_put(&debug_channels[DEBUG_DIAGNOSTIC].tx,*s++);
      return 0;
    }
    debug_delay_us(1);
  }
  return -1;
}

/* Register-only, lock-protected snapshots for a UART-less tablet. No guest
 * pointers or raw OTP data are exposed. This remains callable after a USB
 * command failure, since diagnostics must not depend on successful USB. */
void debug_usb_stats(uint64_t *regs)
{
  regs[0] = running | ((uint64_t)failed << 1) |
            ((uint64_t)(configuration != 0) << 2) |
            ((uint64_t)ep[0].busy << 3) | ((uint64_t)ep[1].busy << 4) |
            ((uint64_t)control_phase << 8);
  regs[1] = poll_count;
  regs[2] = event_count;
  regs[3] = last_event;
  regs[4] = last_setup;
  regs[5] = last_command | ((uint64_t)failure_code << 32);
  regs[6] = last_result | ((uint64_t)last_ep0_trb << 32);
  regs[7] = running ? R(DWC3_GEVNTCOUNT(0)) | ((uint64_t)R(DWC3_DSTS) << 32) : 0;
}
