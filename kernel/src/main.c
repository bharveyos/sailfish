
#include "ascii.h"
#include "boot.h"
#include "debug.h"
#include "gdt.h"
#include "idt.h"
#include "screen.h"
#include "vga.h"
#include <stdint.h>

uint32_t   *fb;
uint32_t	scanline;
uint32_t	height;
uint32_t	width;
extern char start[];
extern char end[];

extern void kernel_entry(KERNEL_SETTINGS *settings, uint64_t stack_top);

int kernel_main(KERNEL_SETTINGS *settings)
{
	fb = (uint32_t *)(uint64_t)settings->fb_addr;
	scanline = settings->fb_scanline;
	height = settings->fb_height;
	width = settings->fb_width;
	clear_screen(fb, width, height, scanline, VGA_COLOR(FOREGROUND_BLACK, BACKGROUND_BLACK));
	gdt_init();
	idt_init();
	kprint("We are printing from kernel\n");
	kerror("AHHHH Panicccc!\n");
	kprint("Kernel memory initialized starting at: %p\n", start);
	kprint("Kernel memory initialized ending at: %p\n", end);
	system_memory_info(settings);
	while (1)
	{
	}
	return 0;
}