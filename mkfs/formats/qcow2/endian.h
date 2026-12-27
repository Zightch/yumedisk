#ifndef YUMEDISK_ENDIAN_H
#define YUMEDISK_ENDIAN_H

#include <stddef.h>
#include <stdint.h>

/* Big-endian wire helpers and checked unsigned arithmetic. */
uint16_t read_be16(const uint8_t* bytes);
uint32_t read_be32(const uint8_t* bytes);
uint64_t read_be64(const uint8_t* bytes);

void write_be16(uint8_t* bytes, uint16_t value);
void write_be32(uint8_t* bytes, uint32_t value);
void write_be64(uint8_t* bytes, uint64_t value);

/* Return 1 on success, 0 on overflow / invalid alignment or divisor. */
int checked_add_u64(uint64_t left, uint64_t right, uint64_t* out);
int checked_mul_u64(uint64_t left, uint64_t right, uint64_t* out);
int align_up_u64(uint64_t value, uint64_t alignment, uint64_t* out);
int div_round_up_u64(uint64_t value, uint64_t divisor, uint64_t* out);

#endif
