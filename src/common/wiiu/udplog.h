#pragma once
// OSReport -> UDP broadcast :4405 (tag "azahar") and log.txt in the app's SD folder.
// Link with -Wl,--wrap=OSReport and call udplog_init() early in main().
#ifdef __cplusplus
extern "C" {
#endif
void udplog_init(void);
// Opens the UDP broadcast socket (dev builds: done by udplog_init; release builds: only on request)
void udplog_open_socket(void);
void udplog_raw(const char *line, int len);
/// Last SD lines out and the socket closed (what the atexit handler does), for a quick _Exit
void udplog_stop(void);
#ifdef __cplusplus
}
#endif
