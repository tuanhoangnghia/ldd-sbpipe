obj-m := simplebuf.o
KDIR := $(HOME)/linux-5.15.163
PWD := $(shell pwd)

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean

# hai muc duoi chay trong guest
load:
	sudo insmod ./simplebuf.ko

unload:
	sudo rmmod simplebuf
