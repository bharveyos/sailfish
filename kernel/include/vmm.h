#ifndef VMM_H
#define VMM_H

#include "boot.h"
#include "memutils.h"
#include "pmm.h"
#include <cpuid.h>
#include <stddef.h>
#include <stdint.h>

#define VMM_PAGE_SIZE 4096u
#define VMM_WRITABLE (UINT64_C(1) << 1)

uint8_t vmm_init(const KERNEL_SETTINGS *settings);

uint8_t vmm_map_page(uint64_t virtual_address, uint64_t physical_address, uint64_t flags);
uint8_t vmm_translate(uint64_t virtual_address, uint64_t *physical_address);
uint8_t vmm_unmap_page(uint64_t virtual_address, uint64_t *physical_address);

void   *vmm_alloc_pages(size_t page_count);
uint8_t vmm_free_pages(void *base);

volatile void *vmm_map_mmio(uint64_t physical_address, size_t size);
uint8_t		   vmm_unmap_mmio(volatile void *base);

#endif
