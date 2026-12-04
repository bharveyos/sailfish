#ifndef DEBUG_H
#define DEBUG_H

#include "ascii.h"
#include "boot.h"
#include "vga.h"
#include <stdarg.h>
#include <stdint.h>

#define X86_PAGE_SIZE 4096
#define SYS_INFO 1

void	 kerror(const char *text, ...);
uint64_t system_memory_info(KERNEL_SETTINGS *settings, int sys_info);
void	 print_system_memory(uint64_t pages);

#endif
