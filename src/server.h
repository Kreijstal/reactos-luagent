#ifndef LUAGENT_SERVER_H
#define LUAGENT_SERVER_H

/* server_run returns 0 when the loop ends normally, SERVER_ERR_BIND when the
 * listener could not be bound or put into listening state on bind_host (the
 * caller may retry another address), and SERVER_ERR_INIT for every other
 * failure (no Lua bootstrap, no loop handle) -- retrying on another address
 * cannot fix those. */
#define SERVER_ERR_INIT (-1)
#define SERVER_ERR_BIND (-2)

int server_run(const char *bind_host, int port);

#endif
