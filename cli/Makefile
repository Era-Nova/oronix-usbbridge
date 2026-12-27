CC ?= cc
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Werror
LDFLAGS ?=

BINS := oronix-usb oronix-usb-serial oronix-usb-flash oronix-usb-tools
TESTS := test_oronix_usb test_oronix_usb_serial test_oronix_usb_flash test_vtty_daemon
MULTICALL_OBJS := oronix_usb_mc.o oronix_usb_serial_mc.o vtty_daemon.o oronix_usb_flash_mc.o oronix_usb_tools_main.o

.PHONY: all test clean

all: $(BINS)

oronix-usb: oronix-usb.c jx_vusb_proto.h
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ oronix-usb.c

oronix-usb-serial: oronix-usb-serial.c vtty_daemon.c usb_serial_internal.h jx_vusb_proto.h jx_vtty_proto.h
	$(CC) $(CFLAGS) -pthread $(LDFLAGS) -o $@ oronix-usb-serial.c vtty_daemon.c

oronix-usb-flash: oronix-usb-flash.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ oronix-usb-flash.c

oronix_usb_mc.o: oronix-usb.c jx_vusb_proto.h
	$(CC) $(CFLAGS) -DORONIX_USB_MULTICALL -c -o $@ oronix-usb.c

oronix_usb_serial_mc.o: oronix-usb-serial.c usb_serial_internal.h jx_vusb_proto.h jx_vtty_proto.h
	$(CC) $(CFLAGS) -pthread -DORONIX_USB_MULTICALL -c -o $@ oronix-usb-serial.c

vtty_daemon.o: vtty_daemon.c usb_serial_internal.h jx_vusb_proto.h jx_vtty_proto.h
	$(CC) $(CFLAGS) -pthread -c -o $@ vtty_daemon.c

oronix_usb_flash_mc.o: oronix-usb-flash.c
	$(CC) $(CFLAGS) -DORONIX_USB_MULTICALL -c -o $@ oronix-usb-flash.c

oronix_usb_tools_main.o: oronix_usb_tools_main.c
	$(CC) $(CFLAGS) -c -o $@ oronix_usb_tools_main.c

oronix-usb-tools: $(MULTICALL_OBJS)
	$(CC) $(CFLAGS) -pthread $(LDFLAGS) -o $@ $(MULTICALL_OBJS)

test_oronix_usb: test_oronix_usb.c jx_vusb_proto.h
	$(CC) $(CFLAGS) -pthread $(LDFLAGS) -o $@ test_oronix_usb.c

test_oronix_usb_serial: test_oronix_usb_serial.c oronix-usb-serial.c usb_serial_internal.h jx_vusb_proto.h jx_vtty_proto.h
	$(CC) $(CFLAGS) -pthread $(LDFLAGS) -o $@ test_oronix_usb_serial.c

test_oronix_usb_flash: test_oronix_usb_flash.c oronix-usb-flash.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_oronix_usb_flash.c

test_vtty_daemon: test_vtty_daemon.c vtty_daemon.c oronix_usb_serial_mc.o usb_serial_internal.h jx_vusb_proto.h jx_vtty_proto.h
	$(CC) $(CFLAGS) -pthread $(LDFLAGS) -o $@ test_vtty_daemon.c oronix_usb_serial_mc.o

test: $(BINS) $(TESTS)
	./test_oronix_usb
	./test_oronix_usb_serial
	./test_oronix_usb_flash
	./test_vtty_daemon

clean:
	rm -f $(BINS) $(TESTS) $(MULTICALL_OBJS) *.o
