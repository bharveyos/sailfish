#include "vmm.h"

#define PAGE_OFFSET_MASK ((uint64_t)VMM_PAGE_SIZE - 1)
#define LOW_CANONICAL_LIMIT (UINT64_C(1) << 47)
#define TABLE_ENTRIES 512u
#define TABLE_LEVELS 4u
#define VMM_WINDOW_SIZE (UINT64_C(1) << 30)
#define VMM_RAM_BASE UINT64_C(0xffff900000000000)
#define VMM_MMIO_BASE (VMM_RAM_BASE + VMM_WINDOW_SIZE)
#define PTE_PRESENT (UINT64_C(1) << 0)
#define PTE_PWT (UINT64_C(1) << 3)
#define PTE_PCD (UINT64_C(1) << 4)
#define PTE_PAT (UINT64_C(1) << 7)
#define PTE_LARGE (UINT64_C(1) << 7)
#define PTE_PINNED (UINT64_C(1) << 9)
#define PTE_RANGE_FIRST (UINT64_C(1) << 10)
#define PTE_RANGE_LAST (UINT64_C(1) << 11)
#define PTE_LARGE_PAT (UINT64_C(1) << 12)
#define IA32_PAT 0x277u
#define PAT_UNCACHEABLE 0u
#define CPUID_PAT (1u << 16)
#define ACPI_RSDP_SIZE 36u
#define CR0_WP (UINT64_C(1) << 16)
#define CR4_PGE (UINT64_C(1) << 7)
#define CR4_LA57 (UINT64_C(1) << 12)

static_assert(VMM_PAGE_SIZE == PMM_PAGE_SIZE, "page tables require one PMM frame");

extern char start[], end[];

static uint64_t kernel_root;
static uint64_t physical_mask;
static uint64_t mmio_cache_flags;

static uint64_t *table_pointer(uint64_t physical_address) { return (uint64_t *)(uintptr_t)physical_address; }

static uint8_t canonical(uint64_t address)
{
	return address < LOW_CANONICAL_LIMIT || address >= ~(LOW_CANONICAL_LIMIT - 1);
}

static unsigned table_index(uint64_t address, unsigned level)
{
	return (address >> (39 - 9 * level)) & (TABLE_ENTRIES - 1);
}

static void load_cr3(uint64_t physical_address) { asm volatile("mov %0, %%cr3" : : "r"(physical_address) : "memory"); }

static uint64_t alloc_zeroed_frame(void)
{
	uint64_t physical_address = pmm_alloc(PMM_DRAM, 0, 0);
	if (physical_address == PMM_INVALID_ADDRESS)
		return physical_address;
	if (physical_address >= LOW_CANONICAL_LIMIT || (physical_address & ~physical_mask))
	{
		pmm_free(PMM_DRAM, 0, physical_address, 0);
		return PMM_INVALID_ADDRESS;
	}
	memset(table_pointer(physical_address), 0, VMM_PAGE_SIZE);
	return physical_address;
}

/* Leave a new branch disconnected until all its tables are allocated. */
static uint8_t walk_tables(uint64_t root, uint64_t address, uint8_t create, uint64_t *path[TABLE_LEVELS])
{
	uint64_t *table = table_pointer(root);
	uint64_t *publish = NULL;
	uint64_t  new_tables[TABLE_LEVELS - 1];
	unsigned  count = 0;
	for (unsigned level = 0; level < TABLE_LEVELS - 1; ++level)
	{
		uint64_t *entry = &table[table_index(address, level)];
		path[level] = entry;
		if (*entry & PTE_PRESENT)
		{
			table = table_pointer(*entry & physical_mask);
			continue;
		}
		if (!create)
			return 0;
		uint64_t child = alloc_zeroed_frame();
		if (child == PMM_INVALID_ADDRESS)
		{
			while (count)
				pmm_free(PMM_DRAM, 0, new_tables[--count], 0);
			return 0;
		}
		new_tables[count++] = child;
		if (publish)
			*entry = child | PTE_PRESENT | VMM_WRITABLE;
		else
			publish = entry;
		table = table_pointer(child);
	}
	path[TABLE_LEVELS - 1] = &table[table_index(address, TABLE_LEVELS - 1)];
	if (publish)
		*publish = new_tables[0] | PTE_PRESENT | VMM_WRITABLE;
	return 1;
}

static uint8_t map_page(uint64_t root, uint64_t address, uint64_t physical_address, uint64_t flags)
{
	uint64_t *path[TABLE_LEVELS];
	if (!walk_tables(root, address, 1, path))
		return 0;

	uint64_t *entry = path[TABLE_LEVELS - 1];
	uint64_t  mapping = physical_address | flags | PTE_PRESENT;
	if (*entry & PTE_PRESENT)
		return (flags & PTE_PINNED) && *entry == mapping;
	*entry = mapping;
	return 1;
}

static uint64_t page_entry(uint64_t address)
{
	uint64_t *path[TABLE_LEVELS];
	if (!walk_tables(kernel_root, address, 0, path))
		return 0;
	return *path[TABLE_LEVELS - 1];
}

static uint64_t uncacheable_flags(void)
{
	unsigned eax, ebx, ecx, edx;
	if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx) || !(edx & CPUID_PAT))
		return PTE_PCD | PTE_PWT;

	unsigned low, high;
	asm volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(IA32_PAT));
	uint64_t pat = ((uint64_t)high << 32) | low;
	for (unsigned index = 0; index < 8; ++index)
		if (((pat >> (index * 8)) & 0xffu) == PAT_UNCACHEABLE)
			return ((index & 1u) ? PTE_PWT : 0) | ((index & 2u) ? PTE_PCD : 0) | ((index & 4u) ? PTE_PAT : 0);
	return UINT64_MAX;
}

/* Convert the firmware's PAT index to the equivalent encoding in a 4 KiB PTE. */
static uint8_t framebuffer_cache_flags(uint64_t firmware_root, uint64_t address, uint64_t *flags)
{
	uint64_t *table = table_pointer(firmware_root);
	for (unsigned level = 0; level < TABLE_LEVELS; ++level)
	{
		uint64_t entry = table[table_index(address, level)];
		if (!(entry & PTE_PRESENT))
			return 0;
		if (level == TABLE_LEVELS - 1)
		{
			*flags = entry & (PTE_PWT | PTE_PCD | PTE_PAT);
			return 1;
		}
		if (level && (entry & PTE_LARGE))
		{
			*flags = entry & (PTE_PWT | PTE_PCD);
			if (entry & PTE_LARGE_PAT)
				*flags |= PTE_PAT;
			return 1;
		}
		table = table_pointer(entry & physical_mask);
	}
	return 0;
}

static uint8_t identity_map(uint64_t root, uint64_t base, uint64_t size, uint64_t firmware_root)
{
	if (!size)
		return 1;
	uint64_t limit = (physical_mask | PAGE_OFFSET_MASK) + 1;
	if (base >= LOW_CANONICAL_LIMIT || size > LOW_CANONICAL_LIMIT - base || base >= limit || size > limit - base)
		return 0;

	uint64_t last_page = (base + size - 1) & ~PAGE_OFFSET_MASK;
	for (uint64_t page = base & ~PAGE_OFFSET_MASK; page <= last_page; page += VMM_PAGE_SIZE)
	{
		uint64_t cache_flags = 0;
		if (firmware_root && !framebuffer_cache_flags(firmware_root, page, &cache_flags))
			return 0;
		if (!map_page(root, page, page, VMM_WRITABLE | PTE_PINNED | cache_flags))
			return 0;
	}
	return 1;
}

static uint8_t map_boot_memory(uint64_t root, const KERNEL_SETTINGS *settings, uint64_t firmware_root)
{
	uint64_t stride = settings->mmap_desc_size;
	if (stride < sizeof(SAILFISH_EFI_MEMORY_DESCRIPTOR) || settings->mmap_size % stride ||
		settings->stack_base_addr >= settings->stack_top_addr)
		return 0;

	uint64_t kernel_start = (uintptr_t)start;
	uint64_t kernel_size = (uintptr_t)end - kernel_start;
	if (!identity_map(root, kernel_start, kernel_size, 0) ||
		!identity_map(root, settings->stack_base_addr, settings->stack_top_addr - settings->stack_base_addr, 0) ||
		!identity_map(root, (uintptr_t)settings, sizeof(*settings), 0) ||
		!identity_map(root, settings->mmap_addr, settings->mmap_size, 0) ||
		(settings->x86_64.acpi_ptr && !identity_map(root, settings->x86_64.acpi_ptr, ACPI_RSDP_SIZE, 0)) ||
		!identity_map(root, settings->fb_addr, settings->fb_size, firmware_root))
		return 0;

	for (uint64_t offset = 0; offset < settings->mmap_size; offset += stride)
	{
		const SAILFISH_EFI_MEMORY_DESCRIPTOR *desc = (const void *)(uintptr_t)(settings->mmap_addr + offset);
		if (!desc->NumberOfPages || (desc->Type != SF_EfiConventionalMemory && desc->Type != SF_EfiACPIReclaimMemory &&
									 desc->Type != SF_EfiACPIMemoryNVS))
			continue;
		uint64_t base = desc->PhysicalStart;
		uint64_t pages = desc->NumberOfPages;
		if (base == 0)
		{
			base += VMM_PAGE_SIZE;
			--pages;
		}
		if (pages > UINT64_MAX / VMM_PAGE_SIZE || !identity_map(root, base, pages * VMM_PAGE_SIZE, 0))
			return 0;
	}
	return 1;
}

static void free_tables(uint64_t root, unsigned level)
{
	if (level < TABLE_LEVELS - 1)
	{
		const uint64_t *table = table_pointer(root);
		for (unsigned index = 0; index < TABLE_ENTRIES; ++index)
			if (table[index] & PTE_PRESENT)
				free_tables(table[index] & physical_mask, level + 1);
	}
	pmm_free(PMM_DRAM, 0, root, 0);
}

uint8_t vmm_init(const KERNEL_SETTINGS *settings)
{
	uint64_t cr3, cr4;
	asm volatile("mov %%cr4, %0" : "=r"(cr4));
	if (!settings || kernel_root || (cr4 & CR4_LA57))
		return 0;

	unsigned eax, ebx, ecx, edx;
	unsigned physical_bits = 36;
	if (__get_cpuid(0x80000008u, &eax, &ebx, &ecx, &edx))
		physical_bits = eax & 0xffu;
	if (physical_bits < 36 || physical_bits > 52)
		return 0;
	physical_mask = ((UINT64_C(1) << physical_bits) - 1) & ~PAGE_OFFSET_MASK;
	mmio_cache_flags = uncacheable_flags();

	asm volatile("mov %%cr3, %0" : "=r"(cr3));
	uint64_t root = alloc_zeroed_frame();
	if (root == PMM_INVALID_ADDRESS)
		return 0;
	if (!map_boot_memory(root, settings, cr3 & physical_mask))
	{
		free_tables(root, 0);
		return 0;
	}

	/* Flush any global firmware translations before installing the kernel root. */
	if (cr4 & CR4_PGE)
		asm volatile("mov %0, %%cr4" : : "r"(cr4 & ~CR4_PGE) : "memory");
	load_cr3(root);
	if (cr4 & CR4_PGE)
		asm volatile("mov %0, %%cr4" : : "r"(cr4) : "memory");
	uint64_t cr0;
	asm volatile("mov %%cr0, %0" : "=r"(cr0));
	asm volatile("mov %0, %%cr0" : : "r"(cr0 | CR0_WP) : "memory");
	kernel_root = root;
	return 1;
}

uint8_t vmm_map_page(uint64_t virtual_address, uint64_t physical_address, uint64_t flags)
{
	if (!kernel_root || !canonical(virtual_address) || (virtual_address & PAGE_OFFSET_MASK) ||
		virtual_address - VMM_RAM_BASE < 2 * VMM_WINDOW_SIZE || (physical_address & ~physical_mask) ||
		(flags & ~VMM_WRITABLE))
		return 0;
	return map_page(kernel_root, virtual_address, physical_address, flags);
}

uint8_t vmm_translate(uint64_t virtual_address, uint64_t *physical_address)
{
	if (!kernel_root || !physical_address || !canonical(virtual_address))
		return 0;

	uint64_t entry = page_entry(virtual_address);
	if (!(entry & PTE_PRESENT))
		return 0;
	*physical_address = (entry & physical_mask) | (virtual_address & PAGE_OFFSET_MASK);
	return 1;
}

static uint8_t unmap_page(uint64_t virtual_address, uint64_t *physical_address)
{
	uint64_t *path[TABLE_LEVELS];
	if (!walk_tables(kernel_root, virtual_address, 0, path))
		return 0;

	uint64_t entry = *path[TABLE_LEVELS - 1];
	if (!(entry & PTE_PRESENT) || (entry & PTE_PINNED))
		return 0;
	*path[TABLE_LEVELS - 1] = 0;

	uint64_t empty_tables[TABLE_LEVELS - 1];
	unsigned count = 0;
	for (unsigned level = TABLE_LEVELS - 1; level > 0; --level)
	{
		uint64_t	   *parent = path[level - 1];
		uint64_t		table_address = *parent & physical_mask;
		const uint64_t *table = table_pointer(table_address);
		unsigned		index = 0;
		while (index < TABLE_ENTRIES && !(table[index] & PTE_PRESENT))
			++index;
		if (index != TABLE_ENTRIES)
			break;
		*parent = 0;
		empty_tables[count++] = table_address;
	}

	if (count)
		load_cr3(kernel_root);
	else
		asm volatile("invlpg (%0)" : : "r"(virtual_address) : "memory");
	while (count)
		pmm_free(PMM_DRAM, 0, empty_tables[--count], 0);
	*physical_address = entry & physical_mask;
	return 1;
}

uint8_t vmm_unmap_page(uint64_t virtual_address, uint64_t *physical_address)
{
	if (!kernel_root || !physical_address || !canonical(virtual_address) || (virtual_address & PAGE_OFFSET_MASK) ||
		virtual_address - VMM_RAM_BASE < 2 * VMM_WINDOW_SIZE)
		return 0;
	return unmap_page(virtual_address, physical_address);
}

static uint64_t find_range(uint64_t window, size_t page_count)
{
	if (!kernel_root || !page_count || page_count > VMM_WINDOW_SIZE / VMM_PAGE_SIZE)
		return 0;

	size_t available = 0;
	for (uint64_t page = window; page < window + VMM_WINDOW_SIZE; page += VMM_PAGE_SIZE)
	{
		if (page_entry(page) & PTE_PRESENT)
			available = 0;
		else if (++available == page_count)
			return page - (available - 1) * VMM_PAGE_SIZE;
	}
	return 0;
}

static uint64_t range_flags(size_t index, size_t page_count)
{
	uint64_t flags = VMM_WRITABLE;
	if (!index)
		flags |= PTE_RANGE_FIRST;
	if (index + 1 == page_count)
		flags |= PTE_RANGE_LAST;
	return flags;
}

static void release_range(uint64_t base, size_t page_count, uint8_t free_frames)
{
	for (size_t index = 0; index < page_count; ++index)
	{
		uint64_t frame;
		if (unmap_page(base + index * VMM_PAGE_SIZE, &frame) && free_frames)
			pmm_free(PMM_DRAM, 0, frame, 0);
	}
}

static uint8_t unmap_range(uint64_t window, uint64_t base, uint8_t free_frames)
{
	if (!kernel_root || base - window >= VMM_WINDOW_SIZE || !(page_entry(base) & PTE_RANGE_FIRST))
		return 0;

	for (uint64_t page = base; page < window + VMM_WINDOW_SIZE; page += VMM_PAGE_SIZE)
	{
		uint64_t entry = page_entry(page);
		if (!(entry & PTE_PRESENT) || (page != base && (entry & PTE_RANGE_FIRST)))
			return 0;
		if (entry & PTE_RANGE_LAST)
		{
			release_range(base, (page - base) / VMM_PAGE_SIZE + 1, free_frames);
			return 1;
		}
	}
	return 0;
}

void *vmm_alloc_pages(size_t page_count)
{
	uint64_t base = find_range(VMM_RAM_BASE, page_count);
	if (!base)
		return NULL;

	for (size_t index = 0; index < page_count; ++index)
	{
		uint64_t frame = alloc_zeroed_frame();
		if (frame != PMM_INVALID_ADDRESS)
		{
			if (map_page(kernel_root, base + index * VMM_PAGE_SIZE, frame, range_flags(index, page_count)))
				continue;
			pmm_free(PMM_DRAM, 0, frame, 0);
		}
		release_range(base, index, 1);
		return NULL;
	}
	return (void *)(uintptr_t)base;
}

uint8_t vmm_free_pages(void *base)
{
	uint64_t address = (uintptr_t)base;
	if (address & PAGE_OFFSET_MASK)
		return 0;
	return unmap_range(VMM_RAM_BASE, address, 1);
}

volatile void *vmm_map_mmio(uint64_t physical_address, size_t size)
{
	if (!kernel_root || mmio_cache_flags == UINT64_MAX || !size)
		return NULL;
	uint64_t limit = (physical_mask | PAGE_OFFSET_MASK) + 1;
	if (physical_address >= limit || size > limit - physical_address)
		return NULL;
	uint64_t first = physical_address & ~PAGE_OFFSET_MASK;
	size_t	 page_count = (physical_address + size - 1 - first) / VMM_PAGE_SIZE + 1;
	uint64_t base = find_range(VMM_MMIO_BASE, page_count);
	if (!base)
		return NULL;

	for (size_t index = 0; index < page_count; ++index)
	{
		uint64_t frame = first + index * VMM_PAGE_SIZE;
		uint64_t flags = range_flags(index, page_count) | mmio_cache_flags;
		/* Reject aliases of pinned boot memory that may use a different cache type. */
		if ((frame >= LOW_CANONICAL_LIMIT || !(page_entry(frame) & PTE_PINNED)) &&
			map_page(kernel_root, base + index * VMM_PAGE_SIZE, frame, flags))
			continue;
		release_range(base, index, 0);
		return NULL;
	}
	return (volatile void *)(uintptr_t)(base + (physical_address & PAGE_OFFSET_MASK));
}

uint8_t vmm_unmap_mmio(volatile void *base)
{
	return unmap_range(VMM_MMIO_BASE, (uintptr_t)base & ~PAGE_OFFSET_MASK, 0);
}
