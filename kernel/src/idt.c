#include "idt.h"

#define IDT_MAX_DESCRIPTORS 256
uint8_t		 vectors[IDT_MAX_DESCRIPTORS];
extern void *isr_stub_table[];

__attribute__((aligned(16))) idt_entry_t idt[256];
idtr_t									 idtr;

void exception_handler() { asm volatile("cli; hlt"); }

_Noreturn void page_fault_handler(uint64_t address, uint64_t error, uint64_t instruction)
{
	kprint("\nPAGE FAULT at 0x%x (RIP 0x%x, error 0x%x)\n", address, instruction, error);
	for (;;)
		asm volatile("cli; hlt");
}

void idt_set_descriptor(uint8_t vector, void *isr, uint8_t flags)
{
	idt_entry_t *descriptor = &idt[vector];

	descriptor->isr_lb = (uintptr_t)isr & 0xFFFF;
	descriptor->kernel_cs = 0x08;
	descriptor->ist = 0;
	descriptor->attributes = flags;
	descriptor->isr_mb = (uintptr_t)isr >> 16;
	descriptor->isr_hb = (uintptr_t)isr >> 32;
	descriptor->reserved = 0;
}

void idt_init()
{
	idtr.base = (uintptr_t)&idt[0];
	idtr.limit = (uint16_t)sizeof(idt_entry_t) * IDT_MAX_DESCRIPTORS - 1;

	for (uint8_t vector = 0; vector < 32; vector++)
	{
		idt_set_descriptor(vector, isr_stub_table[vector], 0x8E);
		vectors[vector] = 1;
	}

	asm volatile("lidt %0" : : "m"(idtr));
	/* External interrupts remain masked until the kernel configures an IRQ controller. */
}
