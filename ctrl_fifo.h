#ifndef CTRL_FIFO_H_
#define CTRL_FIFO_H_

#include <stdint.h>

void ctrl_fifo_poll(void);

// Run the commands in $BLASTEM_CTRL_INIT (one per line) once, before the machine's first
// instruction. No-op when the variable is unset. See ctrl_fifo.c.
void ctrl_fifo_run_init(void);

// --ctrl / --init: used instead of BLASTEM_CTRL_SOCK / BLASTEM_CTRL_INIT when non-null;
// no_env_sock ignores BLASTEM_CTRL_SOCK (headless: the socket is off unless --ctrl).
void ctrl_fifo_set_paths(const char *sock_path, const char *init_path, uint8_t no_env_sock);

// Run one control command, as if it came over the socket.
void ctrl_fifo_command(const char *line);

// Point kit_prof at the running Genesis 68K and VDP (no-op for other systems).
void kit_prof_bind_system(void);

#endif //CTRL_FIFO_H_
