#ifndef PORT_LOG_H
#define PORT_LOG_H

/* printf-style logging to stderr. Also backs OS_Printf. */
void Port_Log(const char *fmt, ...);

#endif /* PORT_LOG_H */
