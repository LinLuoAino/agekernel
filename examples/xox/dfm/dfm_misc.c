#include <stddef.h>
#include <stdint.h>

void *memcpy(void *destination, const void *source, size_t size)
{
    uint8_t *output = destination;
    const uint8_t *input = source;

    while (size--)
        *output++ = *input++;
    return destination;
}

void *memmove(void *destination, const void *source, size_t size)
{
    uint8_t *output = destination;
    const uint8_t *input = source;

    if (output < input) {
        while (size--)
            *output++ = *input++;
    } else if (output > input) {
        output += size;
        input += size;
        while (size--)
            *--output = *--input;
    }
    return destination;
}

void *memset(void *destination, int value, size_t size)
{
    uint8_t *output = destination;

    while (size--)
        *output++ = (uint8_t)value;
    return destination;
}
