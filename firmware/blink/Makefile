# GD32F303VGT6 custom blink — builds blink.bin to flash at 0x08004000 (over SWD).
CROSS  ?= arm-none-eabi-
CC      = $(CROSS)gcc
OBJCOPY = $(CROSS)objcopy

CFLAGS  = -mcpu=cortex-m4 -mthumb -mfpu=fpv4-sp-d16 -mfloat-abi=hard \
          -O2 -ffreestanding -ffunction-sections -fdata-sections -Wall -Wextra -g
LDFLAGS = -T gd32f303_app.ld -nostdlib -Wl,--gc-sections -Wl,-Map=blink.map

SRC = startup_gd32f303.c system_gd32f303.c main.c

all: blink.bin

blink.elf: $(SRC) gd32f303_app.ld
	$(CC) $(CFLAGS) $(LDFLAGS) $(SRC) -o $@

blink.bin: blink.elf
	$(OBJCOPY) -O binary $< $@
	@echo "size:" && $(CROSS)size blink.elf

# flash and probe drive an SWD programmer, so they run only with BENCH=1 (the rule: ../bench_guard.mk).
BENCH_TARGETS := flash probe
include ../bench_guard.mk

# Flash via SWD straight to the app base; bootloader at 0x08000000 is left intact.
flash: blink.bin
	@$(BENCH_ONLY) openocd -f interface/stlink.cfg -f target/stm32f1x.cfg \
	  -c "program blink.bin 0x08004000 verify reset exit"

# Read the RDP / option byte and a quick attach test (Stage-0 go/no-go).
probe:
	@$(BENCH_ONLY) openocd -f interface/stlink.cfg -f target/stm32f1x.cfg \
	  -c "init" -c "mdw 0x1FFFF800 1" -c "exit"

clean:
	rm -f *.elf *.bin *.map

.PHONY: all flash probe clean
