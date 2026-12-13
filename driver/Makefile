# Kernel source directory
KDIR ?= $(HOME)/linux-5.15.163

# simplebuf object file to build simplebuf.ko
obj-m += sbpipe.o

# Current working directory
PWD := $(shell pwd)

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules # Compile Kernel Module

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean # Delete unecessary files after build

.PHONY: all clean
