#include "pmm.h"

void *bitfield_init(seed_t *bitfield)
{
	int i = 2 ^ (HUGE_PAGE_ORDER / MAX_INT_ORDER);
	while (i--)
	{
		bitfield->rows[i] = 0;
	}
}

void root_init(root_t *root) { root->free_frames = 0; }

void tree_init(tree_t *tree) { tree->free_frames = 0; }

void pmm_init(KERNEL_SETTINGS *settings)
{
	uint64_t memory_bytes = system_memory_info(settings);
	uint64_t trees = __builtin_ceil(memory_bytes / FRAME_PER_TREE);
}

void pmm_assign(uint64_t start, uint64_t end) {}

uint8_t sort_memory(uint8_t *mmap_start, uint64_t desc_size, uint64_t count)
{
	if (desc_size < sizeof(SAILFISH_EFI_MEMORY_DESCRIPTOR))
	{
		kerror("EFI desc size %d greater than struct size of %d ", desc_size, sizeof(SAILFISH_EFI_MEMORY_DESCRIPTOR));
		return -1;
	}
	for (uint64_t i = 0; i + 1 < count; i++)
	{
		for (uint64_t j = 0; j + 1 < count - i; j++)
		{
			SAILFISH_EFI_MEMORY_DESCRIPTOR *a = (SAILFISH_EFI_MEMORY_DESCRIPTOR *)(mmap_start + j * desc_size);

			SAILFISH_EFI_MEMORY_DESCRIPTOR *b = (SAILFISH_EFI_MEMORY_DESCRIPTOR *)(mmap_start + (j + 1) * desc_size);
			if (a->PhysicalStart > b->PhysicalStart)
			{
				uint8_t *p = (uint8_t *)a;
				uint8_t *q = (uint8_t *)b;

				for (uint64_t k = 0; k < desc_size; k++)
				{
					uint8_t temp = p[k];
					p[k] = q[k];
					q[k] = temp;
				}
			}
		}
	}
	return 0;
}

void contiguous_memory_zone(KERNEL_SETTINGS *settings)
{
	uint8_t *mmap_start = (uint8_t *)settings->mmap_addr;
	uint64_t desc_size = settings->mmap_desc_size;
	uint64_t count = settings->mmap_size / settings->mmap_desc_size;

	uint8_t status = sort_memory(mmap_start, desc_size, count);
	if (!status)
		return;

	uint64_t region_start = 0;
	uint64_t region_end = 0;
	uint8_t	 active = 0;

	for (uint64_t i = 0; i < count; i++)
	{
		SAILFISH_EFI_MEMORY_DESCRIPTOR *desc = (SAILFISH_EFI_MEMORY_DESCRIPTOR *)(mmap_start + i * desc_size);

		if (desc->Type != SF_EfiConventionalMemory)
			continue;

		if (desc->NumberOfPages == 0)
			continue;

		uint64_t start = desc->PhysicalStart;
		uint64_t end = start + desc->NumberOfPages * 4096ULL;

		// Extend the current region if contiguous.
		if (active && region_end == start)
		{
			region_end = end;
			continue;
		}

		// Register the previous contiguous region.
		if (active)
		{
			pmm_assign(region_start, region_end - region_start);
		}

		// Start a new region.
		region_start = start;
		region_end = end;
		active = true;
	}

	if (active)
	{
		pmm_assign(region_start, region_end - region_start);
	}
}

void memblock_reserve(uintptr_t base, uint64_t size) {}