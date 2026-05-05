PS5_HOST ?= ps5
PS5_PORT ?= 9021

ifdef PS5_PAYLOAD_SDK
    include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk
else
    $(error PS5_PAYLOAD_SDK is undefined)
endif

CFLAGS := -Wall -Werror -g

all: ddd_pair_dump.elf ddd_pair_dump_verbose.elf

ddd_pair_dump.elf: main.c
	$(CC) $(CFLAGS) -o $@ $^

ddd_pair_dump_verbose.elf: main.c
	$(CC) $(CFLAGS) -DVERBOSE -o $@ $^

clean:
	rm -f ddd_pair_dump.elf ddd_pair_dump_verbose.elf

test: ddd_pair_dump.elf
	$(PS5_DEPLOY) -h $(PS5_HOST) -p $(PS5_PORT) $^

test-verbose: ddd_pair_dump_verbose.elf
	$(PS5_DEPLOY) -h $(PS5_HOST) -p $(PS5_PORT) $^
