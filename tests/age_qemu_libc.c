/*
 * Minimal freestanding libc shim for running existing host C harnesses as
 * bare-metal aarch64 kernels under QEMU.  Output goes to the virt PL011 UART
 * at 0x09000000; allocation is a monotonic static heap.  Formatting is not
 * implemented because the harnesses only print fixed strings and CHECK
 * format strings on failure.
 */

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

FILE *stderr;

static void age_qemu_uart_putc(char character)
{
    volatile unsigned int *uart =
        (volatile unsigned int *)(void *)0x09000000UL;

    while (uart[6] & 0x20U) { }
    uart[0] = (unsigned int)(unsigned char)character;
}

static void age_qemu_uart_write(const char *string)
{
    if (!string)
        string = "(null)";
    while (*string)
        age_qemu_uart_putc(*string++);
}

int printf(const char *format, ...)
{
    age_qemu_uart_write(format);
    return 0;
}

int fprintf(FILE *stream, const char *format, ...)
{
    (void)stream;
    age_qemu_uart_write(format);
    return 0;
}

void *memcpy(void *destination, const void *source, size_t size)
{
    unsigned char *out = destination;
    const unsigned char *in = source;

    while (size--)
        *out++ = *in++;
    return destination;
}

void *memset(void *destination, int value, size_t size)
{
    unsigned char *out = destination;

    while (size--)
        *out++ = (unsigned char)value;
    return destination;
}

int memcmp(const void *left, const void *right, size_t size)
{
    const unsigned char *a = left;
    const unsigned char *b = right;

    while (size--) {
        if (*a != *b)
            return (int)*a - (int)*b;
        ++a;
        ++b;
    }
    return 0;
}

int strcmp(const char *left, const char *right)
{
    while (*left && *left == *right) {
        ++left;
        ++right;
    }
    return (unsigned char)*left - (unsigned char)*right;
}

static unsigned char age_qemu_heap[512U * 1024U];
static size_t age_qemu_heap_used;

void *calloc(size_t count, size_t size)
{
    size_t total;
    void *result;

    if (count && size > (size_t)-1 / count)
        return NULL;
    total = (count * size + 15U) & ~(size_t)15U;
    if (total > sizeof(age_qemu_heap) - age_qemu_heap_used)
        return NULL;
    result = &age_qemu_heap[age_qemu_heap_used];
    age_qemu_heap_used += total;
    memset(result, 0, total);
    return result;
}

void free(void *pointer)
{
    (void)pointer;
}
