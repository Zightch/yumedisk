#ifndef YUMEDISK_MKFS_NTFS_TABLES_H
#define YUMEDISK_MKFS_NTFS_TABLES_H

#include <stddef.h>
#include <stdint.h>

size_t ntfs_build_upcase_table(uint8_t* data, size_t data_capacity);
size_t ntfs_build_attrdef_table(uint8_t* data, size_t data_capacity);

#endif
