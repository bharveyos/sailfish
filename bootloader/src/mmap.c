#include "mmap.h"

#define KERNEL_STACK_PAGES 16

EFI_STATUS exit_boot_services_with_map(EFI_HANDLE image, KERNEL_SETTINGS *settings)
{
	EFI_PHYSICAL_ADDRESS stack = 0xBFFFFFFF;
	EFI_STATUS status = uefi_call_wrapper(BS->AllocatePages, 4, AllocateMaxAddress, EfiLoaderData,
	                                      KERNEL_STACK_PAGES, &stack);
	if (EFI_ERROR(status))
		return status;
	settings->stack_base_addr = stack;
	settings->stack_top_addr = stack + KERNEL_STACK_PAGES * EFI_PAGE_SIZE;

	EFI_MEMORY_DESCRIPTOR *map = NULL;
	UINTN capacity = 0;
	for (;;)
	{
		UINTN size = capacity;
		UINTN key;
		UINTN stride = sizeof(EFI_MEMORY_DESCRIPTOR);
		UINT32 version;
		status = uefi_call_wrapper(BS->GetMemoryMap, 5, &size, map, &key, &stride, &version);
		if (status == EFI_BUFFER_TOO_SMALL)
		{
			if (map)
				uefi_call_wrapper(BS->FreePool, 1, map);
			capacity = size + 8 * stride;
			status = uefi_call_wrapper(BS->AllocatePool, 3, EfiLoaderData, capacity, (VOID **)&map);
			if (EFI_ERROR(status))
				return status;
			continue;
		}
		if (EFI_ERROR(status))
			return status;

		/* No firmware calls that can mutate the map between these two calls. */
		status = uefi_call_wrapper(BS->ExitBootServices, 2, image, key);
		if (status == EFI_INVALID_PARAMETER)
			continue;
		if (EFI_ERROR(status))
			return status;

		settings->mmap_addr = (UINT64)map;
		settings->mmap_size = size;
		settings->mmap_desc_size = stride;
		return EFI_SUCCESS;
	}
}
