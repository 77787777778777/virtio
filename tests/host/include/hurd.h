/* Host-test stand-in for <hurd.h>: the virtio-vsock engine needs no Hurd
   call, only the types which virtio-pci.h names.  */
#ifndef _HOST_STUB_HURD_H
#define _HOST_STUB_HURD_H 1
#include <stdint.h>
#include <errno.h>
typedef uint32_t mach_port_t;
typedef int error_t;
#endif
