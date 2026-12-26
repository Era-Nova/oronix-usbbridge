CC ?= cc
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Werror

.PHONY: all test clean

all: oronix-usb

oronix-usb: oronix-usb.c jx_vusb_proto.h
	$(CC) $(CFLAGS) -o $@ oronix-usb.c

test_oronix_usb: test_oronix_usb.c jx_vusb_proto.h
	$(CC) $(CFLAGS) -pthread -o $@ test_oronix_usb.c

test: oronix-usb test_oronix_usb
	./test_oronix_usb

clean:
	rm -f oronix-usb test_oronix_usb *.o
