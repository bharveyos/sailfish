#include "pmm.h"
#include "debug.h"

#define PMM_CHILD_HUGE 0x8000u
#define PMM_CHILD_PAIR 0x4000u
#define PMM_CHILD_PARTIAL 0x2000u
#define PMM_CHILD_COUNT 0x03ffu
#define PMM_TREE_RESERVED 0x8000u
#define PMM_TREE_COUNT 0x7fffu

#define LOCAL_SYNC 0x8000u
#define LOCAL_SHIFT 16u
#define FREE_THRESHOLD 4u

static pmm_state_t dram;

static_assert(sizeof(pmm_children_t) == PMM_CACHE_LINE, "children of a tree must fit in one cache line");
static_assert(sizeof(pmm_bitmap_t) == PMM_CACHE_LINE, "a bitmap must fit in one cache line");
static_assert(sizeof(pmm_local_t) == PMM_CACHE_LINE, "CPU slots must occupy separate cache lines");
static_assert(ATOMIC_SHORT_LOCK_FREE == 2 && ATOMIC_INT_LOCK_FREE == 2 && ATOMIC_LONG_LOCK_FREE == 2 &&
				  ATOMIC_LLONG_LOCK_FREE == 2,
			  "PMM requires native atomics");

uint16_t pmm_child_load(const pmm_state_t *state, size_t tree, unsigned child)
{
	return atomic_load(&state->children[tree].pairs[child / 2]) >> (16u * (child % 2));
}

unsigned pmm_bitmap_free(const pmm_bitmap_t *bitmap)
{
	unsigned used = 0;
	for (unsigned word = 0; word < PMM_CHILD_WORDS; ++word)
	{
		uint64_t bits = atomic_load(&bitmap->words[word]);
		bits -= (bits >> 1) & UINT64_C(0x5555555555555555);
		bits = (bits & UINT64_C(0x3333333333333333)) + ((bits >> 2) & UINT64_C(0x3333333333333333));
		bits = (bits + (bits >> 4)) & UINT64_C(0x0f0f0f0f0f0f0f0f);
		used += (bits * UINT64_C(0x0101010101010101)) >> 56;
	}
	return PMM_HUGE_FRAMES - used;
}

/* Metadata layout and initialization */

size_t align_up(size_t value, size_t alignment) { return (value + alignment - 1) & ~(alignment - 1); }

size_t upper_size(size_t trees, unsigned cpus)
{
	return align_up(trees * sizeof(_Atomic uint16_t), PMM_CACHE_LINE) +
		   align_up(trees * sizeof(uint64_t), PMM_CACHE_LINE) + cpus * sizeof(pmm_local_t);
}

size_t lower_size(size_t trees) { return trees * (sizeof(pmm_children_t) + PMM_TREE_CHILDREN * sizeof(pmm_bitmap_t)); }

void set_upper(pmm_state_t *state, void *memory)
{
	uint8_t *cursor = memory;
	state->trees = (_Atomic uint16_t *)cursor;
	cursor += align_up(state->tree_count * sizeof(*state->trees), PMM_CACHE_LINE);
	state->tree_pfns = (uint64_t *)cursor;
	cursor += align_up(state->tree_count * sizeof(*state->tree_pfns), PMM_CACHE_LINE);
	state->locals = (pmm_local_t *)cursor;
	for (unsigned cpu = 0; cpu < state->cpu_count; ++cpu)
	{
		atomic_init(&state->locals[cpu].preferred, 0);
		atomic_init(&state->locals[cpu].last_frees, 0);
	}
}

void set_lower(pmm_state_t *state, void *memory)
{
	state->children = memory;
	state->bitmaps = (pmm_bitmap_t *)(state->children + state->tree_count);
}

void block_all(pmm_state_t *state)
{
	for (size_t i = 0; i < state->tree_count * PMM_TREE_CHILDREN; ++i)
		for (unsigned word = 0; word < PMM_CHILD_WORDS; ++word)
			atomic_init(&state->bitmaps[i].words[word], UINT64_MAX);
}

void unblock(pmm_state_t *state, size_t tree, uint64_t first, uint64_t end)
{
	uint64_t base = state->tree_pfns[tree];
	uint64_t tree_end = base + PMM_TREE_FRAMES;
	if (first < base)
		first = base;
	if (end > tree_end)
		end = tree_end;
	if (first >= end)
		return;

	for (unsigned frame = first - base; frame < end - base;)
	{
		unsigned offset = frame % 64;
		unsigned frames = 64 - offset;
		if (frames > end - base - frame)
			frames = end - base - frame;
		uint64_t mask = (UINT64_MAX >> (64 - frames)) << offset;
		size_t	 bitmap = tree * PMM_TREE_CHILDREN + frame / PMM_HUGE_FRAMES;
		unsigned word = (frame / 64) % PMM_CHILD_WORDS;
		atomic_fetch_and_explicit(&state->bitmaps[bitmap].words[word], ~mask, memory_order_relaxed);
		frame += frames;
	}
	state->usable_frames += end - first;
}

const SAILFISH_EFI_MEMORY_DESCRIPTOR *descriptor(const pmm_state_t *state, size_t index)
{
	return (const SAILFISH_EFI_MEMORY_DESCRIPTOR *)(state->map + index * state->map_stride);
}

uint8_t map_init(pmm_state_t *state, const KERNEL_SETTINGS *settings)
{
	size_t	 stride = settings->mmap_desc_size;
	uint8_t *map = (void *)(uintptr_t)settings->mmap_addr;
	if (!map || stride < sizeof(SAILFISH_EFI_MEMORY_DESCRIPTOR) || settings->mmap_size % stride ||
		(uintptr_t)map % _Alignof(SAILFISH_EFI_MEMORY_DESCRIPTOR) ||
		stride % _Alignof(SAILFISH_EFI_MEMORY_DESCRIPTOR) || settings->mmap_size > UINTPTR_MAX - (uintptr_t)map)
		return 0;

	state->map = map;
	state->map_stride = stride;
	state->map_count = settings->mmap_size / stride;

	/* Keep complete variable-stride descriptors and move empty entries to the end. */
	for (size_t i = 1; i < state->map_count; ++i)
	{
		for (size_t j = i; j > 0; --j)
		{
			const SAILFISH_EFI_MEMORY_DESCRIPTOR *a = descriptor(state, j - 1);
			const SAILFISH_EFI_MEMORY_DESCRIPTOR *b = descriptor(state, j);
			if (!b->NumberOfPages || (a->NumberOfPages && a->PhysicalStart <= b->PhysicalStart))
				break;
			uint8_t *left = map + (j - 1) * stride;
			uint8_t *right = left + stride;
			for (size_t byte = 0; byte < stride; ++byte)
			{
				uint8_t saved = left[byte];
				left[byte] = right[byte];
				right[byte] = saved;
			}
		}
	}

	uint64_t previous_end = 0;
	for (size_t i = 0; i < state->map_count; ++i)
	{
		const SAILFISH_EFI_MEMORY_DESCRIPTOR *desc = descriptor(state, i);
		if (!desc->NumberOfPages)
		{
			state->map_count = i;
			break;
		}
		uint64_t pfn = desc->PhysicalStart / PMM_PAGE_SIZE;
		if (desc->PhysicalStart % PMM_PAGE_SIZE || pfn < previous_end ||
			desc->NumberOfPages > UINT64_MAX / PMM_PAGE_SIZE + 1 - pfn)
			return 0;
		previous_end = pfn + desc->NumberOfPages;
	}
	return 1;
}

uint8_t pmm_range_usable(const pmm_state_t *state, uint64_t pfn, unsigned frames)
{
	uint64_t end = pfn + frames;
	uint64_t metadata_end = state->metadata_pfn + state->metadata_frames;
	if (pfn == 0 || (pfn < metadata_end && end > state->metadata_pfn))
		return 0;

	size_t first = 0;
	size_t last = state->map_count;
	while (first < last)
	{
		size_t								  middle = first + (last - first) / 2;
		const SAILFISH_EFI_MEMORY_DESCRIPTOR *desc = descriptor(state, middle);
		if (desc->PhysicalStart / PMM_PAGE_SIZE + desc->NumberOfPages <= pfn)
			first = middle + 1;
		else
			last = middle;
	}
	for (size_t i = first; i < state->map_count; ++i)
	{
		const SAILFISH_EFI_MEMORY_DESCRIPTOR *desc = descriptor(state, i);
		uint64_t							  start = desc->PhysicalStart / PMM_PAGE_SIZE;
		if (start > pfn || desc->Type != SF_EfiConventionalMemory)
			return 0;
		pfn = start + desc->NumberOfPages;
		if (pfn >= end)
			return 1;
	}
	return 0;
}

void init_counts(pmm_state_t *state)
{
	for (size_t tree = 0; tree < state->tree_count; ++tree)
	{
		unsigned total = 0;
		for (unsigned pair = 0; pair < PMM_TREE_CHILDREN / 2; ++pair)
		{
			uint32_t entries = 0;
			for (unsigned half = 0; half < 2; ++half)
			{
				unsigned child = pair * 2 + half;
				unsigned free = pmm_bitmap_free(&state->bitmaps[tree * PMM_TREE_CHILDREN + child]);
				uint16_t entry = free | (free != PMM_HUGE_FRAMES ? PMM_CHILD_PARTIAL : 0);
				entries |= (uint32_t)entry << (16 * half);
				total += free;
			}
			atomic_init(&state->children[tree].pairs[pair], entries);
		}
		atomic_init(&state->trees[tree], total);
	}
}

uint8_t pmm_init(KERNEL_SETTINGS *settings)
{
	pmm_state_t *state = &dram;
	if (!settings || state->ready || !map_init(state, settings))
		return 0;

	state->cpu_count = settings->num_cores ? settings->num_cores : 1;
	state->tree_count = 0;
	uint64_t next_tree = 0;
	uint64_t largest_size = 0;
	uint64_t largest_end = 0;
	uint64_t run_start = 0;
	uint64_t run_end = 0;
	for (size_t i = 0; i < state->map_count; ++i)
	{
		const SAILFISH_EFI_MEMORY_DESCRIPTOR *desc = descriptor(state, i);
		if (desc->Type != SF_EfiConventionalMemory)
			continue;
		uint64_t first = desc->PhysicalStart / PMM_PAGE_SIZE;
		uint64_t end = first + desc->NumberOfPages;
		if (first == 0)
			first = 1;
		if (first == end)
			continue;
		uint64_t tree = first / PMM_TREE_FRAMES;
		uint64_t tree_end = (end - 1) / PMM_TREE_FRAMES + 1;
		if (tree < next_tree)
			tree = next_tree;
		state->tree_count += tree_end - tree;
		next_tree = tree_end;

		if (first != run_end)
			run_start = first;
		run_end = end;
		if (run_end - run_start > largest_size)
		{
			largest_size = run_end - run_start;
			largest_end = run_end;
		}
	}

	size_t upper = upper_size(state->tree_count, state->cpu_count);
	size_t metadata = align_up(upper + lower_size(state->tree_count), PMM_PAGE_SIZE);
	state->metadata_frames = metadata / PMM_PAGE_SIZE;
	if (largest_size < state->metadata_frames || !state->tree_count)
		return 0;

	/* Carve metadata out of one identity-mapped conventional RAM extent. */
	state->metadata_pfn = largest_end - state->metadata_frames;
	uint8_t *memory = (void *)(uintptr_t)(state->metadata_pfn * PMM_PAGE_SIZE);
	set_upper(state, memory);
	set_lower(state, memory + upper);
	block_all(state);

	next_tree = 0;
	size_t index = 0;
	for (size_t i = 0; i < state->map_count; ++i)
	{
		const SAILFISH_EFI_MEMORY_DESCRIPTOR *desc = descriptor(state, i);
		if (desc->Type != SF_EfiConventionalMemory)
			continue;
		uint64_t first = desc->PhysicalStart / PMM_PAGE_SIZE;
		uint64_t end = first + desc->NumberOfPages;
		if (first == 0)
			first = 1;
		if (first == end)
			continue;

		uint64_t tree = first / PMM_TREE_FRAMES;
		uint64_t tree_end = (end - 1) / PMM_TREE_FRAMES + 1;
		for (; tree < tree_end; ++tree)
		{
			if (tree >= next_tree)
			{
				state->tree_pfns[index++] = tree * PMM_TREE_FRAMES;
				next_tree = tree + 1;
			}
			/* Descriptors can share a tree, including the one containing metadata. */
			unblock(state, index - 1, first, end < state->metadata_pfn ? end : state->metadata_pfn);
			unblock(state, index - 1, first > largest_end ? first : largest_end, end);
		}
	}
	init_counts(state);
	state->ready = 1;
	return 1;
}

/* Lower-level frame allocation */

uint8_t child_debit(pmm_children_t *children, unsigned child, unsigned frames)
{
	_Atomic uint32_t *pair = &children->pairs[child / 2];
	unsigned		  shift = 16u * (child % 2);
	uint32_t		  old = atomic_load(pair);
	do
	{
		uint16_t entry = old >> shift;
		if ((entry & PMM_CHILD_HUGE) || (entry & PMM_CHILD_COUNT) < frames)
			return 0;
	} while (!atomic_compare_exchange_weak(pair, &old, old - ((uint32_t)frames << shift)));
	return 1;
}

void child_credit(pmm_children_t *children, unsigned child, unsigned frames)
{
	atomic_fetch_add(&children->pairs[child / 2], (uint32_t)frames << (16u * (child % 2)));
}

uint8_t huge_change(pmm_children_t *children, unsigned child, unsigned order, uint8_t allocate)
{
	_Atomic uint32_t *pair = &children->pairs[child / 2];
	if (order == PMM_MAX_ORDER)
	{
		uint32_t free = PMM_HUGE_FRAMES | ((uint32_t)PMM_HUGE_FRAMES << 16);
		uint32_t marked = PMM_CHILD_HUGE | PMM_CHILD_PAIR;
		uint32_t used = marked | (marked << 16);
		uint32_t expected = allocate ? free : used;
		return atomic_compare_exchange_strong(pair, &expected, allocate ? used : free);
	}

	unsigned shift = 16u * (child % 2);
	uint32_t old = atomic_load(pair);
	uint16_t expected = allocate ? PMM_HUGE_FRAMES : PMM_CHILD_HUGE;
	uint16_t replacement = allocate ? PMM_CHILD_HUGE : PMM_HUGE_FRAMES;
	do
	{
		if ((uint16_t)(old >> shift) != expected)
			return 0;
	} while (!atomic_compare_exchange_weak(pair, &old,
										   (old & ~(UINT32_C(0xffff) << shift)) | ((uint32_t)replacement << shift)));
	return 1;
}

uint64_t low_mask(unsigned frames) { return UINT64_MAX >> (64 - frames); }

int bitmap_allocate(pmm_bitmap_t *bitmap, unsigned frames)
{
	if (frames <= 64)
	{
		uint64_t mask = low_mask(frames);
		for (unsigned word = 0; word < PMM_CHILD_WORDS; ++word)
		{
			uint64_t old = atomic_load(&bitmap->words[word]);
			while (old != UINT64_MAX)
			{
				unsigned bit = (unsigned)__builtin_ctzll(~old) & ~(frames - 1);
				while (bit < 64 && (old & (mask << bit)))
					bit += frames;
				if (bit == 64)
					break;
				if (atomic_compare_exchange_weak(&bitmap->words[word], &old, old | (mask << bit)))
					return (int)(word * 64 + bit);
			}
		}
		return -1;
	}

	/* Claim aligned runs of words optimistically. Each claimed word is ours until rollback. */
	unsigned words = frames / 64;
	for (unsigned first = 0; first < PMM_CHILD_WORDS; first += words)
	{
		unsigned claimed = 0;
		for (; claimed < words; ++claimed)
		{
			uint64_t empty = 0;
			if (!atomic_compare_exchange_strong(&bitmap->words[first + claimed], &empty, UINT64_MAX))
				break;
		}
		if (claimed == words)
			return (int)(first * 64);
		while (claimed)
			atomic_store(&bitmap->words[first + --claimed], 0);
	}
	return -1;
}

uint8_t bitmap_release(pmm_bitmap_t *bitmap, unsigned offset, unsigned frames)
{
	unsigned word = offset / 64;
	if (frames <= 64)
	{
		uint64_t mask = low_mask(frames) << (offset % 64);
		uint64_t old = atomic_load(&bitmap->words[word]);
		do
		{
			if ((old & mask) != mask)
				return 0;
		} while (!atomic_compare_exchange_weak(&bitmap->words[word], &old, old & ~mask));
		return 1;
	}

	unsigned words = frames / 64;
	for (unsigned i = 0; i < words; ++i)
		if (atomic_load(&bitmap->words[word + i]) != UINT64_MAX)
			return 0;
	uint64_t full = UINT64_MAX;
	if (!atomic_compare_exchange_strong(&bitmap->words[word], &full, 0))
		return 0;
	/* The owner releases the remaining words before returning the child credit. */
	for (unsigned i = 1; i < words; ++i)
		atomic_store(&bitmap->words[word + i], 0);
	return 1;
}

uint64_t lower_allocate(pmm_state_t *state, size_t tree, unsigned start, unsigned order)
{
	pmm_children_t *children = &state->children[tree];
	unsigned		frames = 1u << order;
	unsigned		step = order == PMM_MAX_ORDER ? 2 : 1;
	start &= ~(step - 1);

	/* Fill partially used children first for sub-huge requests. */
	unsigned passes = order < PMM_HUGE_ORDER ? 2 : 1;
	for (unsigned pass = 0; pass < passes; ++pass)
	{
		for (unsigned i = 0; i < PMM_TREE_CHILDREN; i += step)
		{
			unsigned child = (start + i) % PMM_TREE_CHILDREN;
			uint64_t pfn = state->tree_pfns[tree] + child * PMM_HUGE_FRAMES;
			if (order >= PMM_HUGE_ORDER)
			{
				if (huge_change(children, child, order, 1))
					return pfn;
				continue;
			}

			uint16_t entry = pmm_child_load(state, tree, child);
			if (pass == 0 && entry == PMM_HUGE_FRAMES)
				continue;
			if (!child_debit(children, child, frames))
				continue;
			int offset = bitmap_allocate(&state->bitmaps[tree * PMM_TREE_CHILDREN + child], frames);
			if (offset >= 0)
				return pfn + (unsigned)offset;
			child_credit(children, child, frames);
		}
	}
	return PMM_INVALID_ADDRESS;
}

uint8_t lower_release(pmm_state_t *state, size_t tree, uint64_t pfn, unsigned order)
{
	unsigned		offset = pfn - state->tree_pfns[tree];
	unsigned		child = offset / PMM_HUGE_FRAMES;
	pmm_children_t *children = &state->children[tree];
	if (order >= PMM_HUGE_ORDER)
		return huge_change(children, child, order, 0);

	unsigned frames = 1u << order;
	uint16_t entry = pmm_child_load(state, tree, child);
	if ((entry & PMM_CHILD_HUGE) || (entry & PMM_CHILD_COUNT) > PMM_HUGE_FRAMES - frames)
		return 0;
	if ((entry & PMM_CHILD_PARTIAL) && !pmm_range_usable(state, pfn, frames))
		return 0;
	if (!bitmap_release(&state->bitmaps[tree * PMM_TREE_CHILDREN + child], offset % PMM_HUGE_FRAMES, frames))
		return 0;
	child_credit(children, child, frames);
	return 1;
}

/* Tree reservations and allocation policy */

size_t local_tree(uint64_t entry)
{
	/* A zero cursor encodes no reservation. */
	return ((entry >> LOCAL_SHIFT) - 1) / PMM_TREE_CHILDREN;
}

uint64_t local_entry(size_t tree, unsigned child, unsigned free)
{
	return ((tree * PMM_TREE_CHILDREN + child + 1) << LOCAL_SHIFT) | free;
}

uint8_t local_has_tree(uint64_t entry) { return (entry >> LOCAL_SHIFT) != 0; }

void unreserve(pmm_state_t *state, size_t tree, unsigned free)
{
	/* Add back the local credit and clear the flag in one atomic update. */
	atomic_fetch_add(&state->trees[tree], (uint16_t)(free - PMM_TREE_RESERVED));
}

void credit(pmm_state_t *state, unsigned cpu, size_t tree, unsigned frames)
{
	_Atomic uint64_t *slot = &state->locals[cpu].preferred;
	uint64_t		  entry = atomic_load(slot);
	while (local_has_tree(entry) && local_tree(entry) == tree)
		if (atomic_compare_exchange_weak(slot, &entry, entry + frames))
			return;
	atomic_fetch_add(&state->trees[tree], frames);
}

uint8_t reserve(pmm_state_t *state, size_t tree, unsigned frames, uint16_t *old)
{
	_Atomic uint16_t *root = &state->trees[tree];
	return !(*old & PMM_TREE_RESERVED) && *old >= frames &&
		   atomic_compare_exchange_strong(root, old, PMM_TREE_RESERVED);
}

void install(pmm_state_t *state, unsigned cpu, size_t tree, unsigned child, unsigned free)
{
	_Atomic uint64_t *slot = &state->locals[cpu].preferred;
	uint64_t		  old = atomic_load(slot);
	do
	{
		if (old == LOCAL_SYNC)
		{
			unreserve(state, tree, free);
			return;
		}
	} while (!atomic_compare_exchange_weak(slot, &old, local_entry(tree, child, free)));
	if (local_has_tree(old))
		unreserve(state, local_tree(old), old & PMM_TREE_COUNT);
}

uint8_t pmm_drain(pmm_state_t *state, unsigned cpu)
{
	_Atomic uint64_t *slot = &state->locals[cpu].preferred;
	uint64_t		  old = atomic_load(slot);
	while (local_has_tree(old))
	{
		if (atomic_compare_exchange_weak(slot, &old, 0))
		{
			unreserve(state, local_tree(old), old & PMM_TREE_COUNT);
			return 1;
		}
	}
	return old != LOCAL_SYNC;
}

uint64_t preferred_allocate(pmm_state_t *state, unsigned cpu, unsigned order, size_t *previous)
{
	_Atomic uint64_t *slot = &state->locals[cpu].preferred;
	unsigned		  frames = 1u << order;
	uint64_t		  old = atomic_load(slot);
	uint8_t			  synced = 0;
	while (local_has_tree(old))
	{
		size_t tree = local_tree(old);
		*previous = tree;
		if ((old & PMM_TREE_COUNT) < frames)
		{
			if (synced)
				break;
			if (!atomic_compare_exchange_weak(slot, &old, LOCAL_SYNC))
				continue;
			/* Concurrent foreign frees and direct debits are ordered by the exchange. */
			unsigned global_free = atomic_exchange(&state->trees[tree], PMM_TREE_RESERVED) & PMM_TREE_COUNT;
			old += global_free;
			atomic_store(slot, old);
			synced = 1;
			continue;
		}
		if (!atomic_compare_exchange_weak(slot, &old, old - frames))
			continue;

		unsigned start = ((old >> LOCAL_SHIFT) - 1) % PMM_TREE_CHILDREN;
		uint64_t pfn = lower_allocate(state, tree, start, order);
		if (pfn == PMM_INVALID_ADDRESS)
		{
			credit(state, cpu, tree, frames);
			break;
		}
		unsigned child = (pfn - state->tree_pfns[tree]) / PMM_HUGE_FRAMES;
		old = atomic_load(slot);
		while (local_has_tree(old) && local_tree(old) == tree &&
			   !atomic_compare_exchange_weak(slot, &old, local_entry(tree, child, old & PMM_TREE_COUNT)))
			;
		return pfn;
	}
	return PMM_INVALID_ADDRESS;
}

/* The paper prioritizes partially used trees to leave nearly empty trees intact. */
tree_class_t tree_class(unsigned free)
{
	if (free < PMM_TREE_FRAMES / 8)
		return TREE_ALLOCATED;
	if (free > PMM_TREE_FRAMES * 7 / 8)
		return TREE_FREE;
	return TREE_PARTIAL;
}

uint64_t reserve_search(pmm_state_t *state, unsigned cpu, unsigned order, size_t first, size_t end, size_t previous,
						tree_class_t first_class, tree_class_t last_class)
{
	for (size_t tree = first; tree < end; ++tree)
	{
		if (tree == previous)
			continue;
		uint16_t	 old = atomic_load(&state->trees[tree]);
		tree_class_t class = tree_class(old & PMM_TREE_COUNT);
		if (class < first_class || class > last_class || !reserve(state, tree, 1u << order, &old))
			continue;
		uint64_t pfn = lower_allocate(state, tree, 0, order);
		if (pfn != PMM_INVALID_ADDRESS)
		{
			unsigned child = (pfn - state->tree_pfns[tree]) / PMM_HUGE_FRAMES;
			install(state, cpu, tree, child, old - (1u << order));
			return pfn;
		}
		unreserve(state, tree, old);
	}
	return PMM_INVALID_ADDRESS;
}

uint64_t pmm_allocate(pmm_state_t *state, unsigned cpu, unsigned order)
{
	size_t	 previous = SIZE_MAX;
	uint64_t pfn = preferred_allocate(state, cpu, order, &previous);
	if (pfn != PMM_INVALID_ADDRESS)
		return pfn;

	if (previous != SIZE_MAX)
	{
		size_t roots_per_line = PMM_CACHE_LINE / sizeof(*state->trees);
		size_t first = previous & ~(roots_per_line - 1);
		size_t end = first + roots_per_line;
		if (end > state->tree_count)
			end = state->tree_count;
		pfn = reserve_search(state, cpu, order, first, end, previous, TREE_PARTIAL, TREE_FREE);
		if (pfn != PMM_INVALID_ADDRESS)
			return pfn;
	}

	tree_class_t first_class = order >= PMM_HUGE_ORDER ? TREE_FREE : TREE_PARTIAL;
	tree_class_t second_class = order >= PMM_HUGE_ORDER ? TREE_PARTIAL : TREE_FREE;
	pfn = reserve_search(state, cpu, order, 0, state->tree_count, previous, first_class, first_class);
	if (pfn == PMM_INVALID_ADDRESS)
		pfn = reserve_search(state, cpu, order, 0, state->tree_count, previous, second_class, second_class);
	if (pfn == PMM_INVALID_ADDRESS)
		pfn = reserve_search(state, cpu, order, 0, state->tree_count, previous, TREE_ALLOCATED, TREE_ALLOCATED);
	if (pfn != PMM_INVALID_ADDRESS)
		return pfn;

	/* Drain foreign reservations on demand. Stop once one supplies the request. */
	for (unsigned other = 0; other < state->cpu_count; ++other)
	{
		if (other == cpu)
			continue;
		uint64_t entry = atomic_load(&state->locals[other].preferred);
		while (local_has_tree(entry))
		{
			size_t	 tree = local_tree(entry);
			unsigned global = atomic_load(&state->trees[tree]) & PMM_TREE_COUNT;
			if (global + (entry & PMM_TREE_COUNT) < (1u << order))
				break;
			if (!atomic_compare_exchange_weak(&state->locals[other].preferred, &entry, 0))
				continue;
			unreserve(state, tree, entry & PMM_TREE_COUNT);
			pfn = reserve_search(state, cpu, order, tree, tree + 1, SIZE_MAX, TREE_ALLOCATED, TREE_FREE);
			if (pfn != PMM_INVALID_ADDRESS)
				return pfn;
			break;
		}
	}

	/* A foreign free can accumulate enough global credit even on a reserved tree. */
	unsigned frames = 1u << order;
	for (size_t tree = 0; tree < state->tree_count; ++tree)
	{
		_Atomic uint16_t *root = &state->trees[tree];
		uint16_t		  old = atomic_load(root);
		while ((old & PMM_TREE_COUNT) >= frames)
		{
			if (!atomic_compare_exchange_weak(root, &old, old - frames))
				continue;
			pfn = lower_allocate(state, tree, 0, order);
			if (pfn != PMM_INVALID_ADDRESS)
				return pfn;
			credit(state, cpu, tree, frames);
			break;
		}
	}
	return PMM_INVALID_ADDRESS;
}

void reserve_on_free(pmm_state_t *state, unsigned cpu, size_t tree)
{
	_Atomic uint64_t *last = &state->locals[cpu].last_frees;
	uint64_t		  key = (tree + 1) << 3;
	uint64_t		  old = atomic_load(last);
	unsigned		  count;
	do
	{
		count = (old & ~UINT64_C(7)) == key ? (old & 7) + 1 : 1;
	} while (!atomic_compare_exchange_weak(last, &old, key | (count == FREE_THRESHOLD ? 0 : count)));
	if (count != FREE_THRESHOLD)
		return;

	uint16_t entry = atomic_load(&state->trees[tree]);
	if (tree_class(entry & PMM_TREE_COUNT) == TREE_PARTIAL && reserve(state, tree, 1, &entry))
		install(state, cpu, tree, 0, entry);
}

uint8_t pmm_release(pmm_state_t *state, unsigned cpu, uint64_t pfn, unsigned order)
{
	size_t first = 0;
	size_t end = state->tree_count;
	while (first < end)
	{
		size_t	 middle = first + (end - first) / 2;
		uint64_t base = state->tree_pfns[middle];
		if (pfn < base)
			end = middle;
		else if (pfn - base >= PMM_TREE_FRAMES)
			first = middle + 1;
		else
		{
			if (!lower_release(state, middle, pfn, order))
				return 0;
			credit(state, cpu, middle, 1u << order);
			uint64_t local = atomic_load(&state->locals[cpu].preferred);
			if (!local_has_tree(local) || local_tree(local) != middle)
				reserve_on_free(state, cpu, middle);
			else if (atomic_load(&state->locals[cpu].last_frees))
				atomic_store(&state->locals[cpu].last_frees, 0);
			return 1;
		}
	}
	return 0;
}

pmm_state_t *get_zone(pmm_zone_t zone, unsigned cpu)
{
	if (zone != PMM_DRAM || !dram.ready || cpu >= dram.cpu_count)
		return NULL;
	return &dram;
}

uint8_t valid_order(unsigned order) { return order <= PMM_MAX_ORDER; }

uint64_t pmm_alloc(pmm_zone_t zone, unsigned cpu, unsigned order)
{
	pmm_state_t *state = get_zone(zone, cpu);
	if (!state || !valid_order(order))
		return PMM_INVALID_ADDRESS;
	uint64_t pfn = pmm_allocate(state, cpu, order);
	if (pfn == PMM_INVALID_ADDRESS)
		return PMM_INVALID_ADDRESS;

	return pfn * PMM_PAGE_SIZE;
}

uint8_t pmm_free(pmm_zone_t zone, unsigned cpu, uint64_t address, unsigned order)
{
	pmm_state_t *state = get_zone(zone, cpu);
	if (!state || !valid_order(order) || address % ((uint64_t)PMM_PAGE_SIZE << order))
		return 0;
	if (!pmm_release(state, cpu, address / PMM_PAGE_SIZE, order))
		return 0;
	return 1;
}

uint8_t pmm_drain_cpu(pmm_zone_t zone, unsigned cpu)
{
	pmm_state_t *state = get_zone(zone, cpu);
	return state && pmm_drain(state, cpu);
}

uint8_t pmm_check(const pmm_state_t *state, uint64_t *free_frames, uint64_t *huge_frames, uint64_t *reservations)
{
	*free_frames = 0;
	*huge_frames = 0;
	*reservations = 0;
	for (size_t tree = 0; tree < state->tree_count; ++tree)
	{
		uint16_t root = atomic_load(&state->trees[tree]);
		unsigned upper = root & PMM_TREE_COUNT;
		unsigned lower = 0;
		if (root & PMM_TREE_RESERVED)
		{
			unsigned owners = 0;
			for (unsigned cpu = 0; cpu < state->cpu_count; ++cpu)
			{
				uint64_t entry = atomic_load(&state->locals[cpu].preferred);
				if (local_has_tree(entry) && local_tree(entry) == tree)
				{
					++owners;
					upper += entry & PMM_TREE_COUNT;
				}
			}
			if (owners != 1)
				return 0;
			++*reservations;
		}
		for (unsigned child = 0; child < PMM_TREE_CHILDREN; ++child)
		{
			uint16_t entry = pmm_child_load(state, tree, child);
			unsigned free = pmm_bitmap_free(&state->bitmaps[tree * PMM_TREE_CHILDREN + child]);
			if (entry & PMM_CHILD_HUGE)
			{
				if (free != PMM_HUGE_FRAMES || (entry & (PMM_CHILD_PARTIAL | PMM_CHILD_COUNT)))
					return 0;
				if ((entry & PMM_CHILD_PAIR) && pmm_child_load(state, tree, child ^ 1) != entry)
					return 0;
				continue;
			}
			if ((entry & PMM_CHILD_COUNT) != free)
				return 0;
			lower += free;
			*huge_frames += free == PMM_HUGE_FRAMES;
		}
		if (lower != upper)
			return 0;
		*free_frames += lower;
	}
	unsigned locals = 0;
	for (unsigned cpu = 0; cpu < state->cpu_count; ++cpu)
	{
		uint64_t entry = atomic_load(&state->locals[cpu].preferred);
		if (entry == LOCAL_SYNC)
			return 0;
		locals += local_has_tree(entry);
	}
	return locals == *reservations && *free_frames <= state->usable_frames;
}

uint8_t pmm_debug(void)
{
	const pmm_state_t *state = &dram;
	uint64_t		   before, huge_before, reservations;
	if (!state->ready || !pmm_check(state, &before, &huge_before, &reservations))
	{
		kerror("PMM FAIL: initial metadata\n");
		return 0;
	}

	kprint("PMM: %d trees, %d metadata pages\n", (uint64_t)state->tree_count, state->metadata_frames);
	kprint("Free: %d base frames, %d huge frames\n", before, huge_before);
	uint8_t	 pair_available = 0;
	uint32_t free_pair = PMM_HUGE_FRAMES | ((uint32_t)PMM_HUGE_FRAMES << 16);
	for (size_t tree = 0; tree < state->tree_count && !pair_available; ++tree)
		for (unsigned pair = 0; pair < PMM_TREE_CHILDREN / 2; ++pair)
			if (atomic_load(&state->children[tree].pairs[pair]) == free_pair)
			{
				pair_available = 1;
				break;
			}

	uint8_t ok = !pmm_free(PMM_DRAM, 0, state->metadata_pfn * PMM_PAGE_SIZE, 0);
	for (unsigned order = 0; order <= PMM_MAX_ORDER; ++order)
	{
		uint64_t allocation = pmm_alloc(PMM_DRAM, 0, order);
		if (allocation == PMM_INVALID_ADDRESS)
		{
			uint8_t required = order == 0 || (order <= PMM_HUGE_ORDER && huge_before != 0) ||
							   (order == PMM_MAX_ORDER && pair_available);
			if (required)
				kerror("Order %d FAIL: allocation\n", (uint64_t)order);
			else
				kprint("Order %d skipped: no aligned block\n", (uint64_t)order);
			ok &= !required;
			continue;
		}

		unsigned frames = 1u << order;
		uint64_t live, huge, owners;
		uint8_t	 valid = allocation % ((uint64_t)frames * PMM_PAGE_SIZE) == 0 &&
						 pmm_range_usable(state, allocation / PMM_PAGE_SIZE, frames) &&
						 pmm_check(state, &live, &huge, &owners) && live + frames == before;
		if (order >= PMM_HUGE_ORDER)
			valid &= !pmm_free(PMM_DRAM, 0, allocation, order - 1);
		uint8_t released = pmm_free(PMM_DRAM, 0, allocation, order);
		valid &= released && !pmm_free(PMM_DRAM, 0, allocation, order);
		if (valid)
			kprint("Order %d PASS at %p\n", (uint64_t)order, (void *)(uintptr_t)allocation);
		else
			kerror("Order %d FAIL at %p\n", (uint64_t)order, (void *)(uintptr_t)allocation);
		ok &= valid;
	}

	uint64_t after, huge_after;
	ok &= pmm_drain_cpu(PMM_DRAM, 0) && pmm_check(state, &after, &huge_after, &reservations) && before == after &&
		  huge_before == huge_after;
	if (ok)
		kprint("PMM PASS: %d free frames restored\n", before);
	else
		kerror("PMM FAIL: allocation or accounting\n");
	return ok;
}
