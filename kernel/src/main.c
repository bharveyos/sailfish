#include "ascii.h"
#include "boot.h"
#include "debug.h"
#include "gdt.h"
#include "idt.h"
#include "keyboard.h"
#include "pmm.h"
#include "screen.h"
#include "shell.h"
#include "vga.h"
#include "vmm.h"
#include <stdint.h>

uint32_t   *fb;
uint32_t	scanline;
uint32_t	height;
uint32_t	width;
extern char start[];
extern char end[];

int kernel_main(KERNEL_SETTINGS *settings)
{
	fb = (uint32_t *)(uintptr_t)settings->fb_addr;
	scanline = settings->fb_scanline;
	height = settings->fb_height;
	width = settings->fb_width;
	clear_screen(fb, width, height, scanline, VGA_COLOR(FOREGROUND_BLACK, BACKGROUND_BLACK));
	gdt_init();
	idt_init();
	kprint("Sailfish kernel at %p to %p\n", start, end);
	kprint("We are printing from kernel\n");
	kprint("Kernel memory initialized starting at: %p\n", start);
	kprint("Kernel memory initialized ending at: %p\n", end);
	kprint("Total cpu cores: %d\n", settings->num_cores);
	system_memory_info(settings, 1);
	if (pmm_init(settings))
	{
		if (!vmm_init(settings))
			kerror("VMM FAIL: could not install kernel page tables\n");
		pmm_debug();
	}
	else
		kerror("PMM FAIL: could not initialize from UEFI memory map\n");

	// if (keyboard_init())
	// 	shell_run();
	// else
	// 	kerror("PS/2 keyboard initialization failed\n");

	for (;;)
		asm volatile("hlt");
}
