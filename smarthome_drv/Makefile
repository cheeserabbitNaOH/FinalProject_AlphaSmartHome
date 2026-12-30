obj-m += smarthome_drv.o

KDIR ?= $(shell if [ -d /lib/modules/$(shell uname -r)/build ]; then \
	echo /lib/modules/$(shell uname -r)/build; \
elif [ -d /usr/src/linux-headers-$(shell uname -r) ]; then \
	echo /usr/src/linux-headers-$(shell uname -r); \
else \
	ls -d /usr/src/linux-headers-* 2>/dev/null | head -n 1; \
fi)

PWD := $(shell pwd)

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
