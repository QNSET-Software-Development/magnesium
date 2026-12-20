#ifndef MG_LSP_H
#define MG_LSP_H

#include <stdbool.h>

/* Runs the language server on stdin and stdout until the client sends
   `exit`, and returns the process exit code: 0 after a shutdown request,
   1 without one. */
int mg_lsp_run(void);

/* For tests: handles one JSON-RPC message the way the server loop does.
   Returns -1 to go on, or the exit code once the message was `exit`. */
int mg_lsp_handle_message(const char *message);

/* For tests: sends each response and notification to `sink` instead of
   stdout; NULL goes back to stdout. */
typedef void (*MgLspSink)(const char *json, void *userdata);
void mg_lsp_set_sink(MgLspSink sink, void *userdata);

/* For tests: closes every document and forgets a shutdown request. */
void mg_lsp_reset(void);

#endif
