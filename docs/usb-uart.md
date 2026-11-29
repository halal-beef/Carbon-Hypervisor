# Exclusive USB debug UART (Exynos7885)

Experimental opt-in support for three uses: Carbon diagnostics, firmware/OS
serial logging, and a bidirectional serial kernel-debug transport. Real-device
USB enumeration and a WinDbg connection, including break-in and resume, were
confirmed by the developer on November 29, 2026. No guest Windows USB driver or
simultaneous controller sharing is part of this design.

## Interface

Carbon takes DWC3 exclusively and exports two USB CDC ACM functions:

- Interfaces 0/1: Carbon diagnostics. Sending `?` returns an EL2 liveness reply.
- Interfaces 2/3: virtual UART, kept binary-clean for guest serial/KD traffic.

The host should bind its CDC ACM driver and expose two serial ports. Identify
them by their USB interface strings rather than assuming fixed COM/tty numbers.
Do not keep a terminal open on the UART/KD port while WinDbg owns it.

The UART is MMIO at `0x1fff0000`, with four-byte register spacing and byte or
DWORD accesses. It implements polled 16550-style data, divisor, control,
line/modem status, scratch, FIFO reset, and loopback registers. IER/IIR register
state exists, but **no guest UART IRQ is advertised or injected**. This is a
DBG2 polled debug port, not a normal interrupt-driven Windows COM device.
Firmware serial settings do not select the USB wire speed.

USB protocol work is polled from UART accesses, SMCs, trapped WFI, and ordinary
GIC CPU-interface accesses. The GIC reads/writes themselves still reach the
physical interface. Carbon does not consume the guest's IAR or change physical
IRQ routing to implement this transport. Queues apply USB OUT backpressure and
report UART TX readiness; diagnostic output cannot enter the UART queue.

WFI trapping changes idle behavior and increases overhead. A CPU that hangs
without making any of these accesses cannot service USB; do not interpret this
as an external hardware debug interface capable of halting arbitrary EL2/EL3
faults. No dependency on the guest scheduler or guest USB interrupt service is
introduced while the kernel debugger is polling its UART.

Stage-2 tables identity-map the guest's 39-bit IPA space except the synthetic
UART and intercepted peripheral pages. DWC3/PHY writes from EL1 are blocked
after activation, and USB-specific clock gates/isolation bits are retained.
Secondary CPU handoff installs the same stage-2 context. An EL3 SMC return also
reinstalls it. Unrelated aborts are not silently treated as UART operations.

The EL2 backend uses a bakery lock with aligned loads/stores and barriers,
not exclusive RMW instructions on MMU-off Device memory. All participating
cores must use Carbon's existing MMU-off EL2 entry convention. The hypervisor
allocation and per-core stacks must remain reserved, as in HypLoaderDxe.
The debug mode does not make Carbon a security boundary against a hostile OS.

## Build and UEFI integration

Builds and device booting are performed by the developer, not automatically by
this feature. From the Carbon tree:

```sh
make TARGET=s5e7885 USB_UART=1 -j32
```

`USB_UART=0` is the default and retains the ordinary PSCI-only path. Target or
mode changes invalidate the object configuration stamp automatically. The
feature currently rejects other SoC targets at build time. Keep a known-good
normal `hyp.bin` before replacing a UEFI payload.

In Mu-Silicium:

1. Copy the newly built Carbon `hyp.bin` to
   `Silicon/Samsung/S5E7885Pkg/Include/Firmware/Hyp.bin`.
2. Set `DEFINE CARBON_USB_DEBUG = TRUE` in
   `Platforms/Samsung/gta3xlltePkg/gta3xllte.dsc` (it defaults to FALSE).
3. Run the usual build command:
   `python build_uefi.py -r DEBUG -d gta3xllte`.
4. Boot the UEFI yourself. USB remains with UEFI in its menu. ReadyToBoot stops
   the UEFI function and activates Carbon, so a disconnect/re-enumeration is
   expected at that handoff. Afterward, UEFI Fastboot/MSD must not restart DWC3.

The opt-in DXE/application SerialPortLib keeps framebuffer logging and mirrors
output to the virtual UART after activation. It checks a handoff configuration
table before issuing any private SMC; early boot must never probe unknown
vendor firmware SMCs. Carbon diagnostics use their separate CDC function.
Firmware output uses bounded waits if no PC drains the USB queue.

HypLoader installs a debug-only DBG2 table after activation: serial subtype
`0x12` (16550 with GAS parameters), SystemMemory, register stride 32 bits,
DWORD access (GAS access encoding 3), no invented UART IRQ or SPCR console.
The developer's tested Windows image accepted this setup and completed a
WinDbg session with break-in and resume. Other Windows versions remain
untested. The guest remains configured for serial KD; the host connects WinDbg
to the **second USB serial function's COM port**.
Do not configure the guest for xHCI USB debugging merely because its UART bytes
are carried over USB.

## Validation and remaining work

An earlier prototype passed the isolated native ARM test: real EL2 stage-2
fault handling, EL1 signed-byte and DWORD UART accesses, GIC forwarding, USB
controller exclusion, two CDC functions, class requests, bidirectional binary
traffic, separate diagnostics, and reset/re-enumeration through WFI polling.

The developer performed the subsequent Carbon/UEFI builds and tablet tests,
including the reset-path corrections described below. Real-device enumeration
exposed both CDC functions, a diagnostic query returned `Carbon EL2 alive`,
and the developer then confirmed working WinDbg connection, break-in and
resume. This validates the intended tablet/firmware/Windows combination; it is
not a report of a newly executed automated regression suite. The developer
retains ownership of builds and device booting. The isolated fixture remains
available for future changes:

```sh
python3 tests/usb_uart_smoke.py /path/to/qemu-system-aarch64 \
  /path/to/exynos7885.bootrom.bin hyp.elf hyp.bin
```

This compiles a small test-only ARM bootstrap, starts a separate QEMU process,
and uses private raw USB transport sockets. It does not attach vhci, run ROM,
modify firmware, or touch physical USB devices. `tests/uart.c` separately checks
register/FIFO/queue behavior and can be compiled with `debug/uart.c` on a host.

Confirmed milestones are real-device USB enumeration, bidirectional Carbon
diagnostics, and an actual Windows kernel-debugging session with break-in and
resume. No separate sustained-load, all-core stress, deep suspend/resume, or
arbitrary EL2/EL3-crash tests are claimed by this result.

## Private SMCCC ABI

Function IDs `0xc200ca00` through `0xc200ca07` are Carbon-private. They take only
register values, never guest pointers:

- `QUERY`: version `0x10000`, capability flags (present/active), UART base, stride.
- `START`: activate the controller and stage-2 context on this core.
- `ATTACH`: install the context on a secondary core when active.
- `POLL`: bounded USB protocol progress.
- `LOG`: up to eight packed diagnostic bytes in x1, length in x2.
- `UART_WRITE`: the same packing for UART TX; x0 returns the accepted count.
- `UART_READ`: requested count in x1 (at most eight); returns count in x0 and
  packed bytes in x1, without consuming bytes beyond that count.
- `UART_STATUS`: current UART line status.

A normal non-debug Carbon build returns not-supported for these IDs. Fatal
exceptions in a debug build record ESR/ELR/FAR/HPFAR/SPSR in
`carbon_debug_fault_record` for an attached debugger and then stop.

## Tablet enumeration follow-up

If the host sees the new link but device-descriptor/address requests time out,
check the two onscreen `Carbon USB:` status lines. The earlier firmware's
`04e8:685d` / `Gadget Serial` descriptor is different from this backend's
`04e8:2143` / `Carbon USB debug` descriptor.

The UEFI handoff now polls from a dedicated 1 ms timer until ExitBootServices,
with a bounded initial five-second configuration wait and a three-second
failure/photo interval. The timer is cancelled at ExitBootServices. This
removes reliance on incidental guest traps during initial host enumeration;
it does not substitute for EL2-side progress after ExitBootServices.

Control completions follow the platform's working UEFI EP0 path rather than
requiring bulk-style HWO/residual checks on SETUP/status events. TRBs include
ISP/IMI for short-packet handling. DCFG initialization preserves non-speed
fields instead of clearing the entire register. These changes were included in the
subsequent developer-built tablet test; the reset-path correction below was
also needed before successful enumeration.

`USB_STATS` (`0xc200ca08`, advertised by QUERY capability bit 2) is a
register-only snapshot. The fields printed on screen are:

- `state`: bit 0 running, bit 1 failed, bit 2 configured, bits 3/4 EP0 OUT/IN
  busy, bits 8+ software control phase (setup/in/out/status).
- `polls`, `events`, `last`: service count, consumed event count and last event.
- `setup`: last eight-byte setup request, packed little-endian.
- `cmd/error`: endpoint/command in the low word; high word failure code
  (1 command timeout, 2 command status error, 3 ring overflow, 4 hardware event).
- `result/trb`: command register result in the low word, last completed EP0
  TRB control in the high word.
- `hw`: GEVNTCOUNT in the low word, DSTS in the high word.

The native fixture now requests the initial 18-byte device descriptor with a
64-byte host capacity and checks these statistics through a real guest SMC.
Rebuild and execute that fixture yourself before hardware testing if desired.

### Reset/STARTTRANSFER failure observed on the tablet

The photographed `state=3`, `events=1`, `last=00000101`, zero `setup`, and
`cmd/error=0000000200000006` identify a running backend that stopped on an EP0
STARTTRANSFER status rejection while handling the first USB reset. They do
not show a parsed descriptor request or successful USB configuration.

The reset handler now preserves an armed SETUP receiver and defers any needed
rearm until CONNECT_DONE, following the existing UsbfnDwc3Dxe control path.
A pending OUT data stage is cancelled rather than mistaken for SETUP. A fresh
control configuration also reestablishes transfer resources when no SETUP
receiver survived. Disconnect no longer starts a new control transfer.

ENDTRANSFER now requests its completion event and allows the same 100 us
settling time used by the working UEFI driver and the tablet kernel. Rejected
STARTTRANSFER commands get at most three attempts, 200 us apart, with fresh
TRB contents. A CMDACT timeout still stops immediately, and a persistent status
error still fails after the bounded retries; successful transfers are not
fabricated. The developer rebuilt and imported these changes and subsequently confirmed
both CDC serial ports and working WinDbg break-in/resume on the tablet. The
agent did not perform those builds or device boots.
