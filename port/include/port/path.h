#ifndef PORT_PATH_H
#define PORT_PATH_H

#include <stddef.h>
#include <types.h>

#define PORT_PATH_MAX 1024

/* dst = dir + '/' + name (name's leading slashes are dropped). Truncates safely. */
void Port_JoinPath(char *dst, size_t dstSize, const char *dir, const char *name);

/* TRUE if a regular file at path can be opened for reading. */
BOOL Port_FileExists(const char *path);

#endif /* PORT_PATH_H */
