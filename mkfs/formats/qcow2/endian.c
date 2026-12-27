#include "endian.h"

uint16_t read_be16(const uint8_t* bytes)
{
    return (uint16_t)(((uint16_t)bytes[0] << 8) | (uint16_t)bytes[1]);
}

uint32_t read_be32(const uint8_t* bytes)
{
    return ((uint32_t)bytes[0] << 24) |
           ((uint32_t)bytes[1] << 16) |
           ((uint32_t)bytes[2] << 8) |
           (uint32_t)bytes[3];
}

uint64_t read_be64(const uint8_t* bytes)
{
    return ((uint64_t)read_be32(bytes) << 32) |
           (uint64_t)read_be32(bytes + 4);
}

void write_be16(uint8_t* bytes, uint16_t value)
{
    bytes[0] = (uint8_t)(value >> 8);
    bytes[1] = (uint8_t)(value & 0xffU);
}

void write_be32(uint8_t* bytes, uint32_t value)
{
    bytes[0] = (uint8_t)(value >> 24);
    bytes[1] = (uint8_t)((value >> 16) & 0xffU);
    bytes[2] = (uint8_t)((value >> 8) & 0xffU);
    bytes[3] = (uint8_t)(value & 0xffU);
}

void write_be64(uint8_t* bytes, uint64_t value)
{
    write_be32(bytes, (uint32_t)(value >> 32));
    write_be32(bytes + 4, (uint32_t)(value & 0xffffffffU));
}

int checked_add_u64(uint64_t left, uint64_t right, uint64_t* out)
{
    if (right > UINT64_MAX - left) {
        return 0;
    }
    *out = left + right;
    return 1;
}

int checked_mul_u64(uint64_t left, uint64_t right, uint64_t* out)
{
    if ((left != 0U) && (right > UINT64_MAX / left)) {
        return 0;
    }
    *out = left * right;
    return 1;
}

int align_up_u64(uint64_t value, uint64_t alignment, uint64_t* out)
{
    uint64_t padding;

    if ((alignment == 0U) || ((alignment & (alignment - 1U)) != 0U)) {
        return 0;
    }
    padding = alignment - 1U;
    if (value > UINT64_MAX - padding) {
        return 0;
    }
    *out = (value + padding) & ~padding;
    return 1;
}

int div_round_up_u64(uint64_t value, uint64_t divisor, uint64_t* out)
{
    uint64_t quotient;
    uint64_t remainder;

    if ((out == NULL) || (divisor == 0U)) {
        return 0;
    }
    quotient = value / divisor;
    remainder = value % divisor;
    if ((quotient == UINT64_MAX) && (remainder != 0U)) {
        return 0;
    }
    *out = quotient + ((remainder != 0U) ? 1U : 0U);
    return 1;
}
