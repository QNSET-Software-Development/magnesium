#ifndef MG_COMMANDS_H
#define MG_COMMANDS_H

#include <stdbool.h>
#include <stdint.h>

/* The commands of the magnesium program, which take the arguments after
   their name and return the exit code. */
int fmt_command(int argc, char **argv);
int test_command(int argc, char **argv);
int repl_command(void);

/* Whether errors on stderr can be colored: stderr is a console or terminal
   and NO_COLOR (no-color.org) is not set. On Windows this also turns on
   the console's handling of ANSI colors. */
bool errors_in_color(void);
bool input_is_terminal(void);

bool ends_with(const char *text, const char *suffix);
/* Parses a whole number that fits in 32 bits. */
bool parse_whole_number(const char *text, uint32_t *out);
/* The text of a script, or of standard input for "-". Prints why it cannot be
   read and returns NULL with the exit code for that. The caller frees it. */
char *read_script(const char *path, int *exit_code);

#endif
