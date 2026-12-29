/* Host-test stand-in for <pciaccess.h>: virtio-pci.h names the type and the
   engine's teardown unmaps a few ranges.  */
#ifndef _HOST_STUB_PCIACCESS_H
#define _HOST_STUB_PCIACCESS_H 1
typedef unsigned long pciaddr_t;
struct pci_device
{
  int domain, bus, dev, func;
};
int pci_device_unmap_range (struct pci_device *, void *, size_t);
#endif
