# Bien dich module sbpipe.ko (chay tren may build co cay nguon kernel da build).
#   make            -> sbpipe.ko (bat W=1 de kiem tra canh bao)
#   make bugs       -> cac phien ban co loi co y trong build/<ten>/sbpipe.ko
#   make clean
KDIR ?= $(HOME)/linux-7.0.14
# kernel duoc build bang gcc-15, module phai dung cung trinh bien dich
KCC  ?= gcc-15

obj-m := sbpipe.o

BUG_VARIANTS := nolock nolock_read nolock_write sleep_in_lock spin_copy

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) CC=$(KCC) W=1 modules

bugs: $(BUG_VARIANTS:%=build/%/sbpipe.ko)

build/%/sbpipe.ko: sbpipe.c bugs/%.patch
	rm -rf build/$*
	mkdir -p build/$*
	cp sbpipe.c build/$*/
	echo 'obj-m := sbpipe.o' > build/$*/Kbuild
	patch -s -d build/$* -p1 < bugs/$*.patch
	$(MAKE) -C $(KDIR) M=$(CURDIR)/build/$* CC=$(KCC) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
	rm -rf build

.PHONY: all bugs clean
