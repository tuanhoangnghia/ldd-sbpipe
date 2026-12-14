# Bien dich chuong trinh test (chay trong may ao, noi se nap module)
CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -Werror
LDLIBS  := -pthread

all: sbtest sbstress

sbtest: sbtest.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

sbstress: sbstress.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

clean:
	rm -f sbtest sbstress

.PHONY: all clean
