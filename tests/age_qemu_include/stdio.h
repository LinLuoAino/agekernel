#ifndef AGE_QEMU_STDIO_H
#define AGE_QEMU_STDIO_H

#include <stddef.h>

typedef struct age_qemu_file FILE;

extern FILE *stderr;

int printf(const char *format, ...);
int fprintf(FILE *stream, const char *format, ...);

#endif
