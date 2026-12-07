obj-m += sc-consumer.o

WAIT_MODE ?= WAIT_MODE_NOTIFY
ccflags-y += -DWAIT_MODE=$(WAIT_MODE)

modules:
	$(MAKE) -C $(KDIR) M=$(PWD) MO=$(PWD)/build modules

modules_install:
	$(MAKE) -C $(KDIR) M=$(PWD) MO=$(PWD)/build modules_install
