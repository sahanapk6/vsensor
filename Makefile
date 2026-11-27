KDIR ?= /lib/modules/$(shell uname -r)/build
CC   ?= gcc
CFLAGS_TOOL := -O2 -Wall -Wextra -Werror -Iinclude

.PHONY: all module tools clean load unload test

all: module tools

module:
	$(MAKE) -C $(KDIR) M=$(CURDIR)/driver modules

tools: tools/vsensor_cli

tools/vsensor_cli: tools/vsensor_cli.c include/vsensor_ioctl.h
	$(CC) $(CFLAGS_TOOL) -o $@ $<

load: module
	sudo insmod driver/vsensor.ko period_ms=50

unload:
	sudo rmmod vsensor

test: all
	sudo ./scripts/test.sh

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR)/driver clean || true
	rm -f tools/vsensor_cli
