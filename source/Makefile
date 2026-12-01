DEVKITPRO ?= /opt/devkitpro
BUILD ?= build
LIBNX ?= $(DEVKITPRO)/libnx
TOOLS := $(DEVKITPRO)/tools/bin
CC := $(DEVKITPRO)/devkitA64/bin/aarch64-none-elf-gcc
CFLAGS := -std=gnu17 -O2 -Wall -Wextra -Werror -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE -ffunction-sections -fdata-sections
CPPFLAGS := -I$(LIBNX)/include -Ivendor -DBUILD_LIBNX='"4.12.0"'

.PHONY: all clean
all: $(BUILD)/lcd-white.nro

$(BUILD):
	mkdir -p "$@"

$(BUILD)/lcd-white.elf: main.c vendor/apm_profile_table.c $(wildcard vendor/sysclk/*.h) Makefile | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -specs=$(LIBNX)/switch.specs -Wl,--gc-sections $< vendor/apm_profile_table.c -L$(LIBNX)/lib -lnx -o "$@"

$(BUILD)/lcd-white.nacp: Makefile | $(BUILD)
	$(TOOLS)/nacptool --create "LCD White" "LCD White" "1.0.0" "$@"

$(BUILD)/lcd-white.nro: $(BUILD)/lcd-white.elf $(BUILD)/lcd-white.nacp
	$(TOOLS)/elf2nro $< "$@" --nacp=$(BUILD)/lcd-white.nacp

clean:
	rm -f "$(BUILD)/lcd-white.elf" "$(BUILD)/lcd-white.nacp" "$(BUILD)/lcd-white.nro"
