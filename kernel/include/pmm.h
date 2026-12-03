#ifndef PMM_H
#define PMM_H

#include "boot.h"
#include "debug.h"
#include <math.h>
#include <stdint.h>

#define HUGE_PAGE_ORDER 9u
#define HUGE_PAGE_SIZE (1u << HUGE_PAGE_ORDER)
#define X86_PAGE_ORDER 0u
#define X86_PAGE_SIZE (1u << X86_PAGE_ORDER)
#define MAX_INT_ORDER 6u
#define FRAME_PER_TREE 16384

/*
	@param free_frames Counter for total free frames up to 16,384 page frames 1st bit is reserved;
*/
typedef struct
{
	uint16_t free_frames;
} tree_t;

/*
	@param free_frames Counter for total free frames up to 16,384 page frames;  Set 1st bit to 1 if huge frame is
   allocated
*/
typedef struct
{
	uint16_t free_frames;
} root_t;

/*
	@param rows Bitfield of 512 bits each for total individual page frames
*/
typedef struct
{
	_Atomic(uint64_t) alignas(8) rows[8];
} seed_t;

typedef struct
{
	uint64_t base;
	uint64_t size;
} physical_region_t;

typedef struct
{
};

void  pmm_init(KERNEL_SETTINGS *settings);
void  tree_init(tree_t *tree);
void  root_init(root_t *root);
void *bitfield_init(seed_t *bitfield);
#endif