#ifndef PMM_H
#define PMM_H

#include "boot.h"
#include "debug.h"
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#define PMM_PAGE_SIZE 4096u
#define PMM_HUGE_ORDER 9u
#define PMM_MAX_ORDER 10u
#define PMM_INVALID_ADDRESS UINT64_MAX

#define PMM_CACHE_LINE 64u
#define PMM_HUGE_FRAMES (1u << PMM_HUGE_ORDER)
#define PMM_TREE_CHILDREN 32u
#define PMM_TREE_FRAMES (PMM_TREE_CHILDREN * PMM_HUGE_FRAMES)
#define PMM_TREE_BYTES ((uint64_t)PMM_TREE_FRAMES * PMM_PAGE_SIZE)
#define PMM_CHILD_WORDS (PMM_HUGE_FRAMES / 64u)

typedef enum
{
	PMM_DRAM
} pmm_zone_t;

typedef struct
{
	alignas(PMM_CACHE_LINE) _Atomic uint64_t words[PMM_CHILD_WORDS];
} pmm_bitmap_t;

typedef struct
{
	alignas(PMM_CACHE_LINE) _Atomic uint32_t pairs[PMM_TREE_CHILDREN / 2];
} pmm_children_t;

typedef struct
{
	alignas(PMM_CACHE_LINE) _Atomic uint64_t preferred;
	_Atomic uint64_t last_frees;
} pmm_local_t;

typedef struct
{
	_Atomic uint16_t *trees;
	uint64_t		 *tree_pfns;
	pmm_local_t		 *locals;
	pmm_children_t	 *children;
	pmm_bitmap_t	 *bitmaps;
	size_t			  tree_count;
	unsigned		  cpu_count;
	uint64_t		  metadata_pfn;
	uint64_t		  metadata_frames;
	uint64_t		  usable_frames;
	const uint8_t	 *map;
	size_t			  map_count;
	size_t			  map_stride;
	uint8_t			  ready;
} pmm_state_t;

uint8_t pmm_init(KERNEL_SETTINGS *settings);

/* CPU is a dense logical CPU index supplied by the caller. Addresses are physical. */
uint64_t pmm_alloc(pmm_zone_t zone, unsigned cpu, unsigned order);
/* The caller must own the live allocation and supply its original order. */
uint8_t pmm_free(pmm_zone_t zone, unsigned cpu, uint64_t address, unsigned order);
uint8_t pmm_drain_cpu(pmm_zone_t zone, unsigned cpu);

uint8_t pmm_debug(void);

typedef enum
{
	TREE_ALLOCATED,
	TREE_PARTIAL,
	TREE_FREE
} tree_class_t;

/* Child metadata */
uint16_t pmm_child_load(const pmm_state_t *state, size_t tree, unsigned child);
unsigned pmm_bitmap_free(const pmm_bitmap_t *bitmap);

/* Metadata layout and initialization */
size_t								  align_up(size_t value, size_t alignment);
size_t								  upper_size(size_t trees, unsigned cpus);
size_t								  lower_size(size_t trees);
void								  set_upper(pmm_state_t *state, void *memory);
void								  set_lower(pmm_state_t *state, void *memory);
void								  block_all(pmm_state_t *state);
void								  unblock(pmm_state_t *state, size_t tree, uint64_t first, uint64_t end);
const SAILFISH_EFI_MEMORY_DESCRIPTOR *descriptor(const pmm_state_t *state, size_t index);
uint8_t								  map_init(pmm_state_t *state, const KERNEL_SETTINGS *settings);
uint8_t								  pmm_range_usable(const pmm_state_t *state, uint64_t pfn, unsigned frames);
void								  init_counts(pmm_state_t *state);

/* Lower-level frame allocation */
uint8_t	 child_debit(pmm_children_t *children, unsigned child, unsigned frames);
void	 child_credit(pmm_children_t *children, unsigned child, unsigned frames);
uint8_t	 huge_change(pmm_children_t *children, unsigned child, unsigned order, uint8_t allocate);
uint64_t low_mask(unsigned frames);
int		 bitmap_allocate(pmm_bitmap_t *bitmap, unsigned frames);
uint8_t	 bitmap_release(pmm_bitmap_t *bitmap, unsigned offset, unsigned frames);
uint64_t lower_allocate(pmm_state_t *state, size_t tree, unsigned start, unsigned order);
uint8_t	 lower_release(pmm_state_t *state, size_t tree, uint64_t pfn, unsigned order);

/* Tree reservations and allocation policy */
size_t		 local_tree(uint64_t entry);
uint64_t	 local_entry(size_t tree, unsigned child, unsigned free);
uint8_t		 local_has_tree(uint64_t entry);
void		 unreserve(pmm_state_t *state, size_t tree, unsigned free);
void		 credit(pmm_state_t *state, unsigned cpu, size_t tree, unsigned frames);
uint8_t		 reserve(pmm_state_t *state, size_t tree, unsigned frames, uint16_t *old);
void		 install(pmm_state_t *state, unsigned cpu, size_t tree, unsigned child, unsigned free);
uint8_t		 pmm_drain(pmm_state_t *state, unsigned cpu);
uint64_t	 preferred_allocate(pmm_state_t *state, unsigned cpu, unsigned order, size_t *previous);
tree_class_t tree_class(unsigned free);
uint64_t	 reserve_search(pmm_state_t *state, unsigned cpu, unsigned order, size_t first, size_t end, size_t previous,
							tree_class_t first_class, tree_class_t last_class);
uint64_t	 pmm_allocate(pmm_state_t *state, unsigned cpu, unsigned order);
void		 reserve_on_free(pmm_state_t *state, unsigned cpu, size_t tree);
uint8_t		 pmm_release(pmm_state_t *state, unsigned cpu, uint64_t pfn, unsigned order);

/* Zone and diagnostic helpers */
pmm_state_t *get_zone(pmm_zone_t zone, unsigned cpu);
uint8_t		 valid_order(unsigned order);
uint8_t		 pmm_check(const pmm_state_t *state, uint64_t *free_frames, uint64_t *huge_frames, uint64_t *reservations);

#endif