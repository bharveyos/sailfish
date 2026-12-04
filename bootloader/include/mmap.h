#ifndef MMAP_H
#define MMAP_H

#include "boot.h"

EFI_STATUS exit_boot_services_with_map(EFI_HANDLE image, KERNEL_SETTINGS *settings);

#endif
