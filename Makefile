PS5_HOST ?= 0.0.0.0
PS5_PORT ?= 9021

ifdef PS5_PAYLOAD_SDK
    include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk
else
    $(error PS5_PAYLOAD_SDK is undefined)
endif

all: netguard.elf

netguard.elf: netguard.c
	$(CC) -Wall -O2 -o $@ $^ -lSceSystemService -lSceRegMgr

test: netguard.elf
	$(PS5_DEPLOY) -h $(PS5_HOST) -p $(PS5_PORT) $^

clean:
	rm -f netguard.elf
