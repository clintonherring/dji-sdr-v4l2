# Out-of-tree build against the running kernel.
#   make
#   make test
#   sudo make install

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD := $(shell pwd)

obj-m += dji_sdr_v4l2.o
dji_sdr_v4l2-y := src/dji_sdr_v4l2.o src/dji_sdr_parse.o

.PHONY: all modules test clean install

all: modules

modules:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

test:
	$(CC) -O2 -Wall -Wextra -o tests/test_parse tests/test_parse.c src/dji_sdr_parse.c
	./tests/test_parse
	$(CC) -O2 -Wall -Wextra -o tests/test_disconnect_lifetime tests/test_disconnect_lifetime.c
	./tests/test_disconnect_lifetime

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
	rm -f tests/test_parse tests/test_disconnect_lifetime

install: modules
	$(MAKE) -C $(KDIR) M=$(PWD) modules_install
	depmod -a
	install -m 755 udev/dji-sdr-bind /usr/local/sbin/dji-sdr-bind
	install -m 644 udev/70-dji-sdr-v4l2.rules /etc/udev/rules.d/70-dji-sdr-v4l2.rules
	install -m 644 udev/dji-sdr-v4l2.conf /etc/modules-load.d/dji-sdr-v4l2.conf
	udevadm control --reload-rules
