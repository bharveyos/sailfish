#include "shell.h"

#define SHELL_LINE_CAPACITY 128

void vm_start(void) { kprint("VM start stub invoked.\n"); }

const char *skip_spaces(const char *line)
{
	while (*line == ' ')
		++line;
	return line;
}

uint8_t match_word(const char **line, const char *word)
{
	const char *input = skip_spaces(*line);
	while (*word && *input == *word)
	{
		++input;
		++word;
	}
	if (*word || (*input && *input != ' '))
		return 0;

	*line = input;
	return 1;
}

void run_command(const char *line)
{
	line = skip_spaces(line);
	if (!*line)
		return;

	if (match_word(&line, "vm") && match_word(&line, "start") && !*skip_spaces(line))
		vm_start();
	else
		kprint("Unknown command. Use 'vm start'.\n");
}

void shell_run(void)
{
	char   line[SHELL_LINE_CAPACITY];
	size_t length = 0;
	size_t overflow = 0;
	kprint("sailfish> ");

	for (;;)
	{
		char key = keyboard_getchar();
		switch (key)
		{
			case '\n':
				kputc('\n');
				if (overflow)
					kprint("Command is too long.\n");
				else
				{
					line[length] = '\0';
					run_command(line);
				}
				length = 0;
				overflow = 0;
				kprint("sailfish> ");
				break;
			case '\b':
				if (overflow)
					--overflow;
				else if (length)
				{
					--length;
					kputc('\b');
				}
				break;
			default:
				if (length == sizeof(line) - 1)
					++overflow;
				else
				{
					if (key == '\t')
						key = ' ';
					line[length++] = key;
					kputc(key);
				}
				break;
		}
	}
}
