#include "keyboard.h"

enum
{
	PS2_DATA = 0x60,
	PS2_STATUS = 0x64,
	PS2_COMMAND = 0x64,
	PS2_OUTPUT_FULL = 1 << 0,
	PS2_INPUT_FULL = 1 << 1,
	PS2_AUX_DATA = 1 << 5,
	PS2_TIMEOUT = 1 << 6,
	PS2_PARITY_ERROR = 1 << 7,
	PS2_KEYBOARD_IRQ = 1 << 0,
	PS2_TRANSLATION = 1 << 6,

	PS2_READ_CONFIG = 0x20,
	PS2_WRITE_CONFIG = 0x60,
	PS2_DISABLE_KEYBOARD_PORT = 0xad,
	PS2_ENABLE_KEYBOARD_PORT = 0xae,
	KEYBOARD_SET_SCANCODES = 0xf0,
	KEYBOARD_ENABLE_SCANNING = 0xf4,
	KEYBOARD_DISABLE_SCANNING = 0xf5,
	KEYBOARD_ACK = 0xfa,
	KEYBOARD_RESEND = 0xfe,
	PS2_POLL_LIMIT = 100000
};

const char keys[128] = {
	[0x0d] = '\t', [0x0e] = '\x60', [0x15] = 'q',  [0x16] = '1', [0x1a] = 'z', [0x1b] = 's',  [0x1c] = 'a',
	[0x1d] = 'w',  [0x1e] = '2',	[0x21] = 'c',  [0x22] = 'x', [0x23] = 'd', [0x24] = 'e',  [0x25] = '4',
	[0x26] = '3',  [0x29] = ' ',	[0x2a] = 'v',  [0x2b] = 'f', [0x2c] = 't', [0x2d] = 'r',  [0x2e] = '5',
	[0x31] = 'n',  [0x32] = 'b',	[0x33] = 'h',  [0x34] = 'g', [0x35] = 'y', [0x36] = '6',  [0x3a] = 'm',
	[0x3b] = 'j',  [0x3c] = 'u',	[0x3d] = '7',  [0x3e] = '8', [0x41] = ',', [0x42] = 'k',  [0x43] = 'i',
	[0x44] = 'o',  [0x45] = '0',	[0x46] = '9',  [0x49] = '.', [0x4a] = '/', [0x4b] = 'l',  [0x4c] = ';',
	[0x4d] = 'p',  [0x4e] = '-',	[0x52] = '\'', [0x54] = '[', [0x55] = '=', [0x5a] = '\n', [0x5b] = ']',
	[0x5d] = '\\', [0x66] = '\b',
};

const char shifted_keys[sizeof(keys)] = {
	[0x0e] = '~', [0x16] = '!', [0x1e] = '@', [0x25] = '$', [0x26] = '#', [0x2e] = '%', [0x36] = '^',
	[0x3d] = '&', [0x3e] = '*', [0x41] = '<', [0x45] = ')', [0x46] = '(', [0x49] = '>', [0x4a] = '?',
	[0x4c] = ':', [0x4e] = '_', [0x52] = '"', [0x54] = '{', [0x55] = '+', [0x5b] = '}', [0x5d] = '|',
};

uint8_t	 extended;
uint8_t	 released;
uint8_t	 left_shift;
uint8_t	 right_shift;
uint8_t	 caps_lock;
uint8_t	 caps_pressed;
unsigned pause_bytes;

uint8_t inb(uint16_t port)
{
	uint8_t value;
	asm volatile("inb %1, %0" : "=a"(value) : "Nd"(port));
	return value;
}

void outb(uint16_t port, uint8_t value) { asm volatile("outb %0, %1" : : "a"(value), "Nd"(port)); }

uint8_t ps2_write(uint16_t port, uint8_t value)
{
	for (unsigned poll = 0; poll < PS2_POLL_LIMIT; ++poll)
	{
		uint8_t status = inb(PS2_STATUS);
		if (status == UINT8_MAX)
			return 0;
		if (!(status & PS2_INPUT_FULL))
		{
			outb(port, value);
			return 1;
		}
		asm volatile("pause");
	}
	return 0;
}

uint8_t ps2_read(uint8_t *value)
{
	uint8_t status = inb(PS2_STATUS);
	if (!(status & PS2_OUTPUT_FULL))
		return 0;

	*value = inb(PS2_DATA);
	return !(status & (PS2_AUX_DATA | PS2_TIMEOUT | PS2_PARITY_ERROR));
}

uint8_t ps2_read_config(uint8_t *config)
{
	if (!ps2_write(PS2_COMMAND, PS2_READ_CONFIG))
		return 0;

	for (unsigned poll = 0; poll < PS2_POLL_LIMIT; ++poll)
	{
		if (ps2_read(config))
			return 1;
		asm volatile("pause");
	}
	return 0;
}

uint8_t keyboard_command(uint8_t command)
{
	for (unsigned attempt = 0; attempt < 3; ++attempt)
	{
		if (!ps2_write(PS2_DATA, command))
			return 0;
		for (unsigned poll = 0; poll < PS2_POLL_LIMIT; ++poll)
		{
			uint8_t response;
			if (ps2_read(&response))
			{
				if (response == KEYBOARD_ACK)
					return 1;
				if (response == KEYBOARD_RESEND)
					break;
			}
			asm volatile("pause");
		}
	}
	return 0;
}

uint8_t keyboard_init(void)
{
	if (!ps2_write(PS2_COMMAND, PS2_DISABLE_KEYBOARD_PORT))
		return 0;

	for (unsigned poll = 0; poll < PS2_POLL_LIMIT && (inb(PS2_STATUS) & PS2_OUTPUT_FULL); ++poll)
		inb(PS2_DATA);

	uint8_t config;
	if (!ps2_read_config(&config) || !ps2_write(PS2_COMMAND, PS2_WRITE_CONFIG) ||
		!ps2_write(PS2_DATA, config & ~(PS2_KEYBOARD_IRQ | PS2_TRANSLATION)) ||
		!ps2_write(PS2_COMMAND, PS2_ENABLE_KEYBOARD_PORT))
		return 0;

	return keyboard_command(KEYBOARD_DISABLE_SCANNING) && keyboard_command(KEYBOARD_SET_SCANCODES) &&
		   keyboard_command(2) && keyboard_command(KEYBOARD_ENABLE_SCANNING);
}

char decode_scancode(uint8_t code)
{
	if (pause_bytes)
	{
		--pause_bytes;
		return '\0';
	}
	switch (code)
	{
		case 0xe0:
			extended = 1;
			return '\0';
		case 0xe1:
			pause_bytes = 7;
			extended = 0;
			released = 0;
			return '\0';
		case 0xf0:
			released = 1;
			return '\0';
		default:
			break;
	}

	uint8_t was_extended = extended;
	uint8_t was_released = released;
	extended = 0;
	released = 0;

	if (was_extended)
		return code == 0x5a && !was_released ? '\n' : '\0';

	switch (code)
	{
		case 0x12:
			left_shift = !was_released;
			return '\0';
		case 0x59:
			right_shift = !was_released;
			return '\0';
		case 0x58:
			if (!was_released && !caps_pressed)
				caps_lock = !caps_lock;
			caps_pressed = !was_released;
			return '\0';
		default:
			break;
	}

	if (was_released || code >= sizeof(keys))
		return '\0';

	char	key = keys[code];
	uint8_t shifted = left_shift || right_shift;
	if (key >= 'a' && key <= 'z')
		return shifted != caps_lock ? key - 'a' + 'A' : key;
	return shifted && shifted_keys[code] ? shifted_keys[code] : key;
}

char keyboard_getchar(void)
{
	for (;;)
	{
		uint8_t code;
		if (ps2_read(&code))
		{
			char key = decode_scancode(code);
			if (key)
				return key;
		}
		asm volatile("pause");
	}
}
