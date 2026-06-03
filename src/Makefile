# SPDX-License-Identifier: GPL-3.0-or-later
# psbutton-payload — PS button press once, then exit.
#
# Build:
#   make
#   make PS4_PAYLOAD_SDK=/path/to/sdk
#
# Deploy (example):
#   orbis-deploy -h <ps4-ip> -p 9021 psbutton.elf

# Export PS4_PAYLOAD_SDK so orbis-clang passes correct --sysroot to the linker
PS4_PAYLOAD_SDK := $(abspath ../external/ps4-payload-sdk)
export PS4_PAYLOAD_SDK

# Forward LLVM_CONFIG if the user has Homebrew LLVM
LLVM_CONFIG ?= $(shell command -v llvm-config 2>/dev/null || ls -d /opt/homebrew/opt/llvm@18/bin/llvm-config 2>/dev/null || ls -d /opt/homebrew/opt/llvm@20/bin/llvm-config 2>/dev/null || ls -d /opt/homebrew/opt/llvm@22/bin/llvm-config 2>/dev/null || echo "")

ifneq ($(wildcard $(PS4_PAYLOAD_SDK)/toolchain/orbis.mk),)
    include $(PS4_PAYLOAD_SDK)/toolchain/orbis.mk
else
    $(error PS4_PAYLOAD_SDK not found at "$(PS4_PAYLOAD_SDK)")
endif

CFLAGS   += -Wall -Wextra -g -O2 -fPIC -fno-stack-protector
LDFLAGS  += -lScePad -lSceUserService -lpthread -ldl
TARGET   := psbutton.elf

.PHONY: all clean

all: $(TARGET)

$(TARGET): psbutton.c
	LLVM_CONFIG="$(LLVM_CONFIG)" $(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

clean:
	rm -f $(TARGET)
