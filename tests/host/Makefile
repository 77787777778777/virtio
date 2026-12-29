# Host build of the vsock control-send test.  The engine (virtio-vsock-dev.c)
# is included by the test as a unit, the transport and the queue are stubbed
# and include/ holds the few Hurd and pciaccess types it names.  Nothing here
# needs the Hurd or a device:
#
#   make -C tests/host
#   ./tests/host/vsock-ctrl-wait
#
# Exit status 0: no packet went out; 1: a control packet went to the wrong
# peer (the fault).
CC ?= cc
CFLAGS ?= -O1 -g -Wall
CPPFLAGS += -pthread
all: vsock-ctrl-wait

vsock-ctrl-wait: vsock-ctrl-wait.c ../../virtio-vsock-dev.c ../../virtio-vsock.h \
                 ../../virtio-pci.h ../../virtio-queue.h ../../virtio-pci-modern.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -I include -I ../.. -o $@ vsock-ctrl-wait.c -lpthread

clean:
	rm -f vsock-ctrl-wait
.PHONY: all clean
