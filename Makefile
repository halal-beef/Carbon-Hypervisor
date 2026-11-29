ifndef TARGET
$(error TARGET is not Set! Please Specifiy a SoC.)
endif

ARCH  = arm64
CROSS = aarch64-linux-gnu

CC      = clang --target=$(CROSS)
OBJCOPY = llvm-objcopy

CFLAGS      = -ffreestanding -Oz -flto -g -fno-pic -fno-pie -mgeneral-regs-only -fno-stack-protector -Iinclude
PLAT_CFLAGS = -Iinclude/$(TARGET)

LDFLAGS = -nostdlib -nostartfiles -static -fuse-ld=lld -Wl,--build-id=none

OBJS      = arch/$(ARCH)/start.o arch/$(ARCH)/helper.o psci/psci.o psci/psci_trampoline.o smc/smc_handler.o main.o
PLAT_OBJS = platform/$(TARGET).o
OBJS += debug/debug.o

# Exclusive USB debug transport; never enabled implicitly on another SoC.
USB_UART ?= 0
ifeq ($(USB_UART),1)
ifneq ($(TARGET),s5e7885)
$(error USB_UART currently requires TARGET=s5e7885)
endif
CFLAGS += -DCARBON_USB_UART -mstrict-align
OBJS += debug/uart.o debug/stage2.o debug/dwc3.o
endif

all: hyp.elf hyp.bin

.PHONY: all clean FORCE
# Mode changes must rebuild objects, including when switching back to PSCI-only.
.build-config: FORCE
	@printf '%s\n' '$(TARGET) USB_UART=$(USB_UART) CFLAGS=$(CFLAGS)' > .build-config.tmp
	@cmp -s .build-config.tmp $@ || cp .build-config.tmp $@
	@rm -f .build-config.tmp

$(OBJS) $(PLAT_OBJS): .build-config

%.o: %.S
	$(CC) $(CFLAGS) $(PLAT_CFLAGS) -c $< -o $@

%.o: %.c
	$(CC) $(CFLAGS) $(PLAT_CFLAGS) -c $< -o $@

hyp.elf: $(OBJS) $(PLAT_OBJS) arch/$(ARCH)/linker.ld
	$(CC) $(CFLAGS) $(PLAT_CFLAGS) $(LDFLAGS) -T arch/$(ARCH)/linker.ld $(OBJS) $(PLAT_OBJS) -o $@

hyp.bin: hyp.elf
	$(OBJCOPY) -O binary $< $@

clean:
	rm -f $(OBJS) $(PLAT_OBJS) debug/*.o .build-config hyp.elf hyp.bin
