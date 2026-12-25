#ifndef YUMEDISK_MKFS_NTFS_TABLES_H
#define YUMEDISK_MKFS_NTFS_TABLES_H

#include <stddef.h>
#include <stdint.h>

size_t ntfs_build_upcase_table(uint8_t* data, size_t data_capacity);
size_t ntfs_build_attrdef_table(uint8_t* data, size_t data_capacity);
const uint8_t* ntfs_upcase_info(size_t* size_out);
const uint8_t* ntfs_root_security_descriptor(size_t* size_out);
const uint8_t* ntfs_metadata_security_descriptor(size_t* size_out);
const uint8_t* ntfs_root_txf_data(size_t* size_out);

#endif
