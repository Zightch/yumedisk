#include "test_util.h"
#include "journal_tests.h"

#include "internal.h"

#include <algorithm>
#include <string>
#include <vector>

extern "C" const img_plugin_desc* yumedisk_img_plugin_entry(void);

namespace {

constexpr std::uint32_t kBlockSize = 1024U * 1024U;
constexpr std::uint64_t kDiskSize = 4ULL * kBlockSize;
constexpr std::uint64_t kOffsetBmap = 1ULL * kBlockSize;

img_status open_vdi(
    const std::string& path,
    std::uint32_t flags,
    std::uint64_t create_size,
    img_io* io)
{
    img_open_request request{};

    request.path = path.c_str();
    request.open_flags = flags;
    request.create_size_bytes = create_size;
    return yumedisk_img_plugin_entry()->open(&request, io);
}

img_status open_vdi_options(
    const std::string& path,
    std::uint32_t flags,
    vdi_file_options* options,
    img_io* io)
{
    return vdi_open_with_options(path.c_str(), flags, options, io);
}

std::vector<std::uint8_t> read_bytes(img_io* io, std::uint64_t offset, std::size_t length)
{
    std::vector<std::uint8_t> data(length, 0U);

    if (img_io_read_at(io, offset, data.data(), data.size()) != IMG_STATUS_OK) {
        data.clear();
    }
    return data;
}

std::vector<std::uint8_t> make_block(std::uint8_t value)
{
    return std::vector<std::uint8_t>(kBlockSize, value);
}

bool all_equal(const std::vector<std::uint8_t>& data, std::uint8_t value)
{
    return std::all_of(data.begin(), data.end(), [value](std::uint8_t byte) {
        return byte == value;
    });
}

bool write_block(img_io* io, std::uint64_t block_index, std::uint8_t value)
{
    const std::vector<std::uint8_t> data = make_block(value);

    return img_io_write_at(io, block_index * kBlockSize, data.data(), data.size()) == IMG_STATUS_OK;
}

bool block_is(img_io* io, std::uint64_t block_index, std::uint8_t value)
{
    return all_equal(read_bytes(io, block_index * kBlockSize, kBlockSize), value);
}

bool patch_u32(const std::string& path, std::uint64_t offset, std::uint32_t value)
{
    unsigned char raw[4];

    raw[0] = static_cast<unsigned char>(value & 0xffU);
    raw[1] = static_cast<unsigned char>((value >> 8U) & 0xffU);
    raw[2] = static_cast<unsigned char>((value >> 16U) & 0xffU);
    raw[3] = static_cast<unsigned char>((value >> 24U) & 0xffU);
    return write_file_at(path, offset, raw, sizeof(raw));
}

bool patch_header_u32(const std::string& path, std::uint64_t field_offset, std::uint32_t value)
{
    return patch_u32(path, VDI_PRE_HEADER_SIZE + field_offset, value);
}

bool patch_bytes(const std::string& path, std::uint64_t offset, const void* data, std::size_t length)
{
    return write_file_at(path, offset, data, length);
}

std::uint32_t read_u32_file(const std::string& path, std::uint64_t offset)
{
    unsigned char raw[4] = { 0U, 0U, 0U, 0U };

    if (!read_file_at(path, offset, raw, sizeof(raw))) {
        return 0U;
    }
    return vdi_read_le32(raw);
}

bool resize_host_file(const std::string& path, std::uint64_t size)
{
    std::error_code error;

    std::filesystem::resize_file(path, size, error);
    return !error;
}

void test_descriptor()
{
    const img_plugin_desc* desc = yumedisk_img_plugin_entry();

    check(desc != nullptr, "vdi plugin returns a descriptor");
    check(desc->abi_version == IMG_PLUGIN_ABI_VERSION, "vdi plugin ABI version");
    check(desc->struct_size == sizeof(img_plugin_desc), "vdi plugin descriptor size");
    check(desc->extension_count == 1U, "vdi plugin declares one extension");
    check(std::strcmp(desc->extensions[0], ".vdi") == 0, "vdi plugin declares .vdi");
}

void test_dynamic_create_and_io()
{
    TempFile file("vdi-dynamic", ".vdi");
    img_io io{};
    vdi_file_info info{};
    std::vector<std::uint8_t> data;

    check(
        open_vdi(file.text(), IMG_OPEN_FLAG_MUST_CREATE, kDiskSize, &io) == IMG_STATUS_OK,
        "vdi creates a dynamic 4 MiB disk");
    check(io.size_bytes == kDiskSize, "vdi dynamic size_bytes");
    check(vdi_file_get_info(&io, &info) == IMG_STATUS_OK, "vdi dynamic get info");
    check(info.image_type == VDI_IMAGE_TYPE_DYNAMIC, "vdi default image type is dynamic");
    check(info.disk_size_bytes == kDiskSize, "vdi info disk size");
    check(info.block_size_bytes == kBlockSize, "vdi default block size is 1 MiB");
    check(info.block_extra_bytes == 0U, "vdi default block extra is 0");
    check(info.blocks_in_image == 4U, "vdi dynamic blocks_in_image");
    check(info.blocks_allocated == 0U, "vdi dynamic starts with no allocated blocks");
    check(info.host_size_bytes == 2U * kBlockSize, "vdi dynamic host starts at offset_data");

    check(block_is(&io, 0U, 0U), "vdi unallocated block reads zero");
    check(write_block(&io, 0U, 0xA1U), "vdi writes block 0");
    check(write_block(&io, 1U, 0xB2U), "vdi writes block 1");
    check(vdi_file_get_info(&io, &info) == IMG_STATUS_OK, "vdi get info after writes");
    check(info.blocks_allocated == 2U, "vdi allocates two blocks");
    check(block_is(&io, 0U, 0xA1U), "vdi reads block 0");
    check(block_is(&io, 1U, 0xB2U), "vdi reads block 1");
    check(block_is(&io, 2U, 0U), "vdi unallocated block 2 stays zero");

    check(
        img_io_fill_range(&io, kBlockSize * 2U, 4096U, 0x5AU) == IMG_STATUS_OK,
        "vdi fill_range allocates block 2");
    data = read_bytes(&io, kBlockSize * 2U, 4096U);
    check(all_equal(data, 0x5AU), "vdi fill_range data matches");
    check(img_io_flush(&io) == IMG_STATUS_OK, "vdi flush succeeds");
    img_io_close(&io);

    check(
        open_vdi(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "vdi reopens dynamic image");
    check(vdi_file_get_info(&io, &info) == IMG_STATUS_OK, "vdi reopened get info");
    check(info.blocks_allocated == 3U, "vdi reopened allocation count");
    check(block_is(&io, 0U, 0xA1U), "vdi reopened block 0");
    check(block_is(&io, 1U, 0xB2U), "vdi reopened block 1");
    data = read_bytes(&io, kBlockSize * 2U, 4096U);
    check(all_equal(data, 0x5AU), "vdi reopened fill range");
    check(
        img_io_write_at(&io, kDiskSize, &data[0], 1U) == IMG_STATUS_INVALID_ARGUMENT,
        "vdi write at end is rejected");
    check(io.size_bytes == kDiskSize, "vdi rejected write does not resize");
    check(
        img_io_read_at(&io, kDiskSize - 1U, &data[0], 2U) == IMG_STATUS_INVALID_ARGUMENT,
        "vdi read crossing end is rejected");
    check(
        img_io_fill_range(&io, kDiskSize, 1U, 0U) == IMG_STATUS_INVALID_ARGUMENT,
        "vdi fill at end is rejected");
    img_io_close(&io);
}

void test_fixed_and_custom_layout()
{
    TempFile fixed_file("vdi-fixed", ".vdi");
    TempFile extra_file("vdi-extra", ".vdi");
    img_io io{};
    vdi_file_info info{};
    vdi_file_options options{};

    options.has_create_disk_size = 1;
    options.create_disk_size_bytes = kDiskSize;
    options.has_create_image_type = 1;
    options.create_image_type = VDI_IMAGE_TYPE_FIXED;
    options.has_create_block_size = 1;
    options.create_block_size_bytes = kBlockSize;
    check(
        open_vdi_options(fixed_file.text(), IMG_OPEN_FLAG_MUST_CREATE, &options, &io) == IMG_STATUS_OK,
        "vdi creates fixed disk");
    check(vdi_file_get_info(&io, &info) == IMG_STATUS_OK, "vdi fixed info");
    check(info.image_type == VDI_IMAGE_TYPE_FIXED, "vdi fixed image type");
    check(info.blocks_allocated == 4U, "vdi fixed allocates all blocks");
    check(info.host_size_bytes == 2U * kBlockSize + kDiskSize, "vdi fixed host size");
    check(write_block(&io, 0U, 0xC3U), "vdi fixed writes block 0");
    check(write_block(&io, 3U, 0xD4U), "vdi fixed writes block 3");
    check(img_io_flush(&io) == IMG_STATUS_OK, "vdi fixed flush");
    img_io_close(&io);

    check(
        open_vdi(fixed_file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "vdi reopens fixed disk");
    check(block_is(&io, 0U, 0xC3U), "vdi fixed reopened block 0");
    check(block_is(&io, 3U, 0xD4U), "vdi fixed reopened block 3");
    img_io_close(&io);

    memset(&options, 0, sizeof(options));
    options.has_create_disk_size = 1;
    options.create_disk_size_bytes = 2ULL * 1024ULL * 1024ULL;
    options.has_create_block_size = 1;
    options.create_block_size_bytes = 512U * 1024U;
    options.has_create_block_extra = 1;
    options.create_block_extra_bytes = 4096U;
    check(
        open_vdi_options(extra_file.text(), IMG_OPEN_FLAG_MUST_CREATE, &options, &io) == IMG_STATUS_OK,
        "vdi creates disk with custom block size and block extra");
    check(vdi_file_get_info(&io, &info) == IMG_STATUS_OK, "vdi custom layout info");
    check(info.block_size_bytes == 512U * 1024U, "vdi custom block size");
    check(info.block_extra_bytes == 4096U, "vdi custom block extra");
    check(info.blocks_in_image == 4U, "vdi custom blocks");
    {
        std::vector<std::uint8_t> data(8192U, 0x6BU);

        check(
            img_io_write_at(&io, 512U * 1024U - 4096U, data.data(), data.size()) == IMG_STATUS_OK,
            "vdi custom layout writes across block boundary");
        check(img_io_flush(&io) == IMG_STATUS_OK, "vdi custom layout flush");
    }
    img_io_close(&io);
    check(
        open_vdi(extra_file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "vdi reopens custom layout");
    {
        std::vector<std::uint8_t> data = read_bytes(&io, 512U * 1024U - 4096U, 8192U);

        check(all_equal(data, 0x6BU), "vdi custom layout data survives reopen");
    }
    img_io_close(&io);
}

void test_uuids_and_repair()
{
    TempFile file("vdi-uuid", ".vdi");
    TempFile repair_file("vdi-repair", ".vdi");
    img_io io{};
    vdi_uuid_set uuids{};
    vdi_uuid_set before{};
    vdi_uuid_set after{};
    vdi_repair_result result{};

    check(
        open_vdi(file.text(), IMG_OPEN_FLAG_MUST_CREATE, kDiskSize, &io) == IMG_STATUS_OK,
        "vdi creates uuid test image");
    check(vdi_file_get_uuids(&io, &uuids) == IMG_STATUS_OK, "vdi get uuids");
    check(!vdi_uuid_is_zero(uuids.image_uuid), "vdi image uuid is nonzero");
    check(!vdi_uuid_is_zero(uuids.modify_uuid), "vdi modify uuid is nonzero");
    check(vdi_uuid_is_zero(uuids.link_uuid), "vdi link uuid starts zero");
    check(vdi_uuid_is_zero(uuids.parent_uuid), "vdi parent uuid starts zero");

    for (std::size_t index = 0U; index < 16U; ++index) {
        uuids.image_uuid[index] = static_cast<std::uint8_t>(index + 1U);
        uuids.modify_uuid[index] = static_cast<std::uint8_t>(0x20U + index);
        uuids.link_uuid[index] = static_cast<std::uint8_t>(0x40U + index);
        uuids.parent_uuid[index] = static_cast<std::uint8_t>(0x60U + index);
    }
    check(vdi_file_set_uuids(&io, &uuids) == IMG_STATUS_OK, "vdi set uuids");
    check(vdi_file_get_uuids(&io, &before) == IMG_STATUS_OK, "vdi get uuids after set");
    check(std::memcmp(&before, &uuids, sizeof(uuids)) == 0, "vdi set uuids round trips");

    check(
        vdi_file_regenerate_uuids(&io, VDI_UUID_REGENERATE_IMAGE | VDI_UUID_REGENERATE_MODIFY) ==
            IMG_STATUS_OK,
        "vdi regenerates image and modify uuids");
    check(vdi_file_get_uuids(&io, &after) == IMG_STATUS_OK, "vdi get uuids after regenerate");
    check(std::memcmp(after.image_uuid, before.image_uuid, 16U) != 0, "vdi image uuid changed");
    check(std::memcmp(after.modify_uuid, before.modify_uuid, 16U) != 0, "vdi modify uuid changed");
    check(std::memcmp(after.link_uuid, before.link_uuid, 16U) == 0, "vdi link uuid unchanged");

    std::memset(after.image_uuid, 0, sizeof(after.image_uuid));
    std::memset(after.modify_uuid, 0, sizeof(after.modify_uuid));
    std::memset(after.link_uuid, 0, sizeof(after.link_uuid));
    std::memset(after.parent_uuid, 0, sizeof(after.parent_uuid));
    check(vdi_file_set_uuids(&io, &after) == IMG_STATUS_OK, "vdi zeroes uuids");
    check(
        vdi_file_check_and_repair(&io, VDI_REPAIR_ALL_SAFE, &result) == IMG_STATUS_OK,
        "vdi safe repair succeeds on zero uuids");
    check(
        (result.applied_flags & VDI_REPAIR_IMAGE_UUID_IF_ZERO) != 0U,
        "vdi repair applies image uuid");
    check(
        (result.applied_flags & VDI_REPAIR_MODIFY_UUID_IF_ZERO) != 0U,
        "vdi repair applies modify uuid");
    check(vdi_file_get_uuids(&io, &after) == IMG_STATUS_OK, "vdi get uuids after repair");
    check(!vdi_uuid_is_zero(after.image_uuid), "vdi repair restores image uuid");
    check(!vdi_uuid_is_zero(after.modify_uuid), "vdi repair restores modify uuid");

    after.link_uuid[0] = 0xAAU;
    after.parent_uuid[0] = 0xBBU;
    check(vdi_file_set_uuids(&io, &after) == IMG_STATUS_OK, "vdi sets base linkage");
    check(
        vdi_file_check_and_repair(&io, VDI_REPAIR_CLEAR_BASE_LINKAGE, &result) == IMG_STATUS_OK,
        "vdi clears base linkage");
    check(
        (result.applied_flags & VDI_REPAIR_CLEAR_BASE_LINKAGE) != 0U,
        "vdi repair reports cleared linkage");
    check(vdi_file_get_uuids(&io, &after) == IMG_STATUS_OK, "vdi get uuids after linkage repair");
    check(vdi_uuid_is_zero(after.link_uuid) && vdi_uuid_is_zero(after.parent_uuid), "vdi linkage cleared");
    img_io_close(&io);

    check(
        open_vdi(repair_file.text(), IMG_OPEN_FLAG_MUST_CREATE, kDiskSize, &io) == IMG_STATUS_OK,
        "vdi creates safe-repair open image");
    img_io_close(&io);
    {
        unsigned char zero[16] = { 0U };
        unsigned char dirty[16];

        std::memset(dirty, 0x55, sizeof(dirty));
        check(
            patch_bytes(
                repair_file.text(),
                VDI_PRE_HEADER_SIZE + VDI_HEADER_OFFSET_UUID_IMAGE,
                zero,
                sizeof(zero)),
            "vdi zeroes image uuid on disk");
        check(
            patch_bytes(
                repair_file.text(),
                VDI_PRE_HEADER_SIZE + VDI_HEADER_OFFSET_UUID_LINK,
                dirty,
                sizeof(dirty)),
            "vdi dirties link uuid on disk");
    }
    check(
        open_vdi(
            repair_file.text(),
            IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
            0U,
            &io) == IMG_STATUS_OK,
        "vdi open with safe repair succeeds");
    check(vdi_file_get_uuids(&io, &after) == IMG_STATUS_OK, "vdi get uuids after open repair");
    check(!vdi_uuid_is_zero(after.image_uuid), "vdi open repair restores image uuid");
    check(vdi_uuid_is_zero(after.link_uuid), "vdi open repair clears link uuid");
    img_io_close(&io);
}

void test_fixed_repair_and_rejects()
{
    TempFile fixed_file("vdi-fixed-repair", ".vdi");
    img_io io{};
    vdi_file_options options{};
    vdi_repair_result result{};
    std::uint32_t entry0;
    std::uint32_t entry1;

    options.has_create_disk_size = 1;
    options.create_disk_size_bytes = kDiskSize;
    options.has_create_image_type = 1;
    options.create_image_type = VDI_IMAGE_TYPE_FIXED;
    check(
        open_vdi_options(fixed_file.text(), IMG_OPEN_FLAG_MUST_CREATE, &options, &io) == IMG_STATUS_OK,
        "vdi creates fixed repair image");
    img_io_close(&io);

    entry0 = 1U;
    entry1 = 0U;
    check(patch_u32(fixed_file.text(), kOffsetBmap + 0U, entry0), "vdi swaps fixed map entry 0");
    check(patch_u32(fixed_file.text(), kOffsetBmap + 4U, entry1), "vdi swaps fixed map entry 1");
    check(
        open_vdi(fixed_file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "vdi opens fixed image with swapped block map");
    check(
        vdi_file_check_and_repair(&io, VDI_REPAIR_FIXED_BLOCK_MAP, &result) == IMG_STATUS_OK,
        "vdi repairs fixed block map");
    check(
        (result.applied_flags & VDI_REPAIR_FIXED_BLOCK_MAP) != 0U,
        "vdi repair reports fixed block map");
    check(read_u32_file(fixed_file.text(), kOffsetBmap + 0U) == 0U, "vdi fixed map entry 0 restored");
    check(read_u32_file(fixed_file.text(), kOffsetBmap + 4U) == 1U, "vdi fixed map entry 1 restored");
    img_io_close(&io);

    {
        TempFile dup("vdi-dup", ".vdi");
        TempFile out_of_range("vdi-range", ".vdi");
        TempFile truncated("vdi-trunc", ".vdi");
        TempFile layout("vdi-layout", ".vdi");

        check(
            open_vdi(dup.text(), IMG_OPEN_FLAG_MUST_CREATE, kDiskSize, &io) == IMG_STATUS_OK,
            "vdi creates duplicate-map image");
        check(write_block(&io, 0U, 0x11U) && write_block(&io, 1U, 0x22U), "vdi writes duplicate-map blocks");
        check(img_io_flush(&io) == IMG_STATUS_OK, "vdi flushes duplicate-map image");
        img_io_close(&io);
        check(patch_u32(dup.text(), kOffsetBmap + 4U, 0U), "vdi makes duplicate block map entry");
        check(
            open_vdi(dup.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_LAYOUT_ERROR,
            "vdi rejects duplicate block map entry");

        check(
            open_vdi(out_of_range.text(), IMG_OPEN_FLAG_MUST_CREATE, kDiskSize, &io) == IMG_STATUS_OK,
            "vdi creates out-of-range image");
        check(write_block(&io, 0U, 0x11U), "vdi writes out-of-range image block");
        check(img_io_flush(&io) == IMG_STATUS_OK, "vdi flushes out-of-range image");
        img_io_close(&io);
        check(patch_u32(out_of_range.text(), kOffsetBmap + 0U, 99U), "vdi makes out-of-range block map entry");
        check(
            open_vdi(out_of_range.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_LAYOUT_ERROR,
            "vdi rejects out-of-range block map entry");

        check(
            open_vdi(truncated.text(), IMG_OPEN_FLAG_MUST_CREATE, kDiskSize, &io) == IMG_STATUS_OK,
            "vdi creates truncated image");
        check(write_block(&io, 0U, 0x11U), "vdi writes truncated image block");
        check(img_io_flush(&io) == IMG_STATUS_OK, "vdi flushes truncated image");
        img_io_close(&io);
        check(resize_host_file(truncated.text(), 2U * kBlockSize), "vdi truncates host file");
        check(
            open_vdi(truncated.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_LAYOUT_ERROR,
            "vdi rejects truncated host file");

        check(
            open_vdi(layout.text(), IMG_OPEN_FLAG_MUST_CREATE, kDiskSize, &io) == IMG_STATUS_OK,
            "vdi creates layout-dirty image");
        img_io_close(&io);
        check(patch_header_u32(layout.text(), VDI_HEADER_OFFSET_OFFSET_DATA, 3U * kBlockSize), "vdi dirties offset_data");
        check(
            open_vdi(layout.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_LAYOUT_ERROR,
            "vdi rejects dirty layout offset");
    }
}

void test_discard_and_compact()
{
    TempFile file("vdi-discard", ".vdi");
    TempFile fixed_file("vdi-discard-fixed", ".vdi");
    TempFile compact_file("vdi-compact", ".vdi");
    img_io io{};
    vdi_file_info info{};
    vdi_file_options options{};

    check(
        open_vdi(file.text(), IMG_OPEN_FLAG_MUST_CREATE, kDiskSize, &io) == IMG_STATUS_OK,
        "vdi creates discard image");
    check(write_block(&io, 0U, 0xA1U), "vdi discard writes block 0");
    check(write_block(&io, 1U, 0xB2U), "vdi discard writes block 1");
    check(write_block(&io, 2U, 0xC3U), "vdi discard writes block 2");
    check(img_io_flush(&io) == IMG_STATUS_OK, "vdi discard flush before discard");
    check(vdi_file_discard_range(&io, kBlockSize, kBlockSize) == IMG_STATUS_OK, "vdi discards block 1");
    check(block_is(&io, 1U, 0U), "vdi discarded block reads zero");
    check(block_is(&io, 0U, 0xA1U) && block_is(&io, 2U, 0xC3U), "vdi discard keeps other blocks");
    check(vdi_file_get_info(&io, &info) == IMG_STATUS_OK, "vdi discard info");
    check(info.blocks_allocated == 2U, "vdi discard frees block");
    check(vdi_file_discard_range(&io, 0U, 512U) == IMG_STATUS_OK, "vdi partial discard");
    {
        std::vector<std::uint8_t> head = read_bytes(&io, 0U, 1024U);

        check(all_equal(std::vector<std::uint8_t>(head.begin(), head.begin() + 512), 0U), "vdi partial discard zeroes prefix");
        check(all_equal(std::vector<std::uint8_t>(head.begin() + 512, head.end()), 0xA1U), "vdi partial discard keeps suffix");
    }
    check(vdi_file_discard_range(&io, kDiskSize, 1U) == IMG_STATUS_LAYOUT_ERROR, "vdi discard rejects out-of-range");
    check(img_io_flush(&io) == IMG_STATUS_OK, "vdi discard flush");
    img_io_close(&io);

    check(
        open_vdi(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "vdi reopens discarded image");
    check(block_is(&io, 1U, 0U), "vdi discarded block stays zero after reopen");
    check(block_is(&io, 2U, 0xC3U), "vdi kept block survives discard");
    img_io_close(&io);

    options.has_create_disk_size = 1;
    options.create_disk_size_bytes = kDiskSize;
    options.has_create_image_type = 1;
    options.create_image_type = VDI_IMAGE_TYPE_FIXED;
    check(
        open_vdi_options(fixed_file.text(), IMG_OPEN_FLAG_MUST_CREATE, &options, &io) == IMG_STATUS_OK,
        "vdi creates fixed discard image");
    check(vdi_file_discard_range(&io, 0U, kBlockSize) == IMG_STATUS_UNSUPPORTED, "vdi fixed rejects discard");
    check(vdi_file_compact(&io) == IMG_STATUS_UNSUPPORTED, "vdi fixed rejects compact");
    img_io_close(&io);

    check(
        open_vdi(compact_file.text(), IMG_OPEN_FLAG_MUST_CREATE, kDiskSize, &io) == IMG_STATUS_OK,
        "vdi creates compact image");
    check(write_block(&io, 0U, 0xA1U), "vdi compact writes block 0");
    check(write_block(&io, 1U, 0xB2U), "vdi compact writes block 1");
    check(write_block(&io, 2U, 0xC3U), "vdi compact writes block 2");
    check(img_io_flush(&io) == IMG_STATUS_OK, "vdi compact flush before patch");
    img_io_close(&io);
    {
        /* Logical 0 -> entry 2 (holds C3), logical 2 -> entry 0 (holds A1),
         * entry 1 becomes a hole. */
        check(patch_u32(compact_file.text(), kOffsetBmap + 0U, 2U), "vdi compact patches map entry 0");
        check(patch_u32(compact_file.text(), kOffsetBmap + 4U, VDI_BLOCK_FREE), "vdi compact patches map entry 1");
        check(patch_u32(compact_file.text(), kOffsetBmap + 8U, 0U), "vdi compact patches map entry 2");
        check(
            patch_header_u32(compact_file.text(), VDI_HEADER_OFFSET_BLOCKS_ALLOCATED, 2U),
            "vdi compact patches blocks_allocated");
    }
    check(
        open_vdi(compact_file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "vdi opens hole image");
    check(vdi_file_get_info(&io, &info) == IMG_STATUS_OK, "vdi hole info");
    check(info.blocks_allocated == 2U, "vdi hole allocation count");
    check(block_is(&io, 0U, 0xC3U), "vdi hole block 0 content");
    check(block_is(&io, 2U, 0xA1U), "vdi hole block 2 content");
    check(vdi_file_compact(&io) == IMG_STATUS_OK, "vdi compacts dynamic image");
    check(vdi_file_get_info(&io, &info) == IMG_STATUS_OK, "vdi compact info");
    check(info.blocks_allocated == 2U, "vdi compact keeps allocation count");
    check(info.host_size_bytes == 2U * kBlockSize + 2U * kBlockSize, "vdi compact shrinks host file");
    check(block_is(&io, 0U, 0xC3U), "vdi compact preserves block 0 content");
    check(block_is(&io, 2U, 0xA1U), "vdi compact preserves block 2 content");
    check(img_io_flush(&io) == IMG_STATUS_OK, "vdi compact flush");
    img_io_close(&io);
    check(
        open_vdi(compact_file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "vdi reopens compacted image");
    check(block_is(&io, 0U, 0xC3U) && block_is(&io, 2U, 0xA1U), "vdi compact content survives reopen");
    img_io_close(&io);
}

void test_resize_dynamic()
{
    TempFile file("vdi-resize-dyn", ".vdi");
    TempFile remap_file("vdi-resize-remap", ".vdi");
    img_io io{};
    vdi_file_info info{};

    check(
        open_vdi(file.text(), IMG_OPEN_FLAG_MUST_CREATE, kDiskSize, &io) == IMG_STATUS_OK,
        "vdi creates dynamic resize image");
    check(write_block(&io, 0U, 0xA1U), "vdi resize writes block 0");
    check(write_block(&io, 1U, 0xB2U), "vdi resize writes block 1");
    check(write_block(&io, 3U, 0xD4U), "vdi resize writes block 3");
    check(img_io_resize(&io, 6ULL * kBlockSize) == IMG_STATUS_OK, "vdi dynamic expands to 6 MiB");
    check(io.size_bytes == 6ULL * kBlockSize, "vdi dynamic expand updates size_bytes");
    check(vdi_file_get_info(&io, &info) == IMG_STATUS_OK, "vdi dynamic expand info");
    check(info.disk_size_bytes == 6ULL * kBlockSize, "vdi dynamic expand disk size");
    check(info.blocks_in_image == 6U, "vdi dynamic expand blocks_in_image");
    check(info.blocks_allocated == 3U, "vdi dynamic expand keeps allocated count");
    check(block_is(&io, 0U, 0xA1U) && block_is(&io, 1U, 0xB2U) && block_is(&io, 3U, 0xD4U), "vdi dynamic expand keeps data");
    check(block_is(&io, 4U, 0U) && block_is(&io, 5U, 0U), "vdi dynamic expanded blocks read zero");
    check(img_io_flush(&io) == IMG_STATUS_OK, "vdi dynamic expand flush");
    img_io_close(&io);

    check(
        open_vdi(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "vdi reopens expanded dynamic image");
    check(io.size_bytes == 6ULL * kBlockSize, "vdi expanded size survives reopen");
    check(block_is(&io, 3U, 0xD4U) && block_is(&io, 5U, 0U), "vdi expanded content survives reopen");
    check(img_io_resize(&io, 2ULL * kBlockSize) == IMG_STATUS_OK, "vdi dynamic shrinks to 2 MiB");
    check(io.size_bytes == 2ULL * kBlockSize, "vdi dynamic shrink updates size_bytes");
    check(vdi_file_get_info(&io, &info) == IMG_STATUS_OK, "vdi dynamic shrink info");
    check(info.blocks_in_image == 2U, "vdi dynamic shrink blocks_in_image");
    check(info.blocks_allocated == 2U, "vdi dynamic shrink frees dropped blocks");
    check(info.host_size_bytes == 2U * kBlockSize + 2U * kBlockSize, "vdi dynamic shrink host size");
    check(block_is(&io, 0U, 0xA1U) && block_is(&io, 1U, 0xB2U), "vdi dynamic shrink keeps kept blocks");
    {
        std::uint8_t byte = 0U;

        check(img_io_read_at(&io, 2ULL * kBlockSize, &byte, 1U) == IMG_STATUS_INVALID_ARGUMENT, "vdi dynamic shrink rejects read past new size");
    }
    check(img_io_flush(&io) == IMG_STATUS_OK, "vdi dynamic shrink flush");
    img_io_close(&io);
    check(
        open_vdi(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "vdi reopens shrunk dynamic image");
    check(io.size_bytes == 2ULL * kBlockSize, "vdi shrunk size survives reopen");
    check(block_is(&io, 0U, 0xA1U), "vdi shrunk data survives reopen");
    img_io_close(&io);

    check(
        open_vdi(remap_file.text(), IMG_OPEN_FLAG_MUST_CREATE, kDiskSize, &io) == IMG_STATUS_OK,
        "vdi creates remap resize image");
    check(write_block(&io, 1U, 0xB2U), "vdi remap writes logical block 1 first");
    check(write_block(&io, 0U, 0xA1U), "vdi remap writes logical block 0 second");
    check(img_io_resize(&io, 1ULL * kBlockSize) == IMG_STATUS_OK, "vdi shrinks to one block with remap");
    check(io.size_bytes == 1ULL * kBlockSize, "vdi remap shrink size");
    check(vdi_file_get_info(&io, &info) == IMG_STATUS_OK, "vdi remap shrink info");
    check(info.blocks_in_image == 1U, "vdi remap blocks_in_image");
    check(info.blocks_allocated == 1U, "vdi remap blocks_allocated");
    check(block_is(&io, 0U, 0xA1U), "vdi remap preserves kept block data");
    check(img_io_flush(&io) == IMG_STATUS_OK, "vdi remap flush");
    img_io_close(&io);
    check(
        open_vdi(remap_file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "vdi reopens remapped image");
    check(block_is(&io, 0U, 0xA1U), "vdi remap data survives reopen");
    img_io_close(&io);
}

void test_resize_invalid_and_fixed()
{
    TempFile file("vdi-resize-invalid", ".vdi");
    TempFile fixed_file("vdi-resize-fixed", ".vdi");
    img_io io{};
    vdi_file_info info{};
    vdi_file_options options{};

    check(
        open_vdi(file.text(), IMG_OPEN_FLAG_MUST_CREATE, kDiskSize, &io) == IMG_STATUS_OK,
        "vdi creates invalid-resize image");
    check(write_block(&io, 0U, 0xA1U), "vdi invalid-resize writes block 0");
    check(img_io_resize(&io, 1000U) == IMG_STATUS_INVALID_ARGUMENT, "vdi resize rejects non-sector size");
    check(io.size_bytes == kDiskSize, "vdi rejected resize keeps size_bytes");
    check(block_is(&io, 0U, 0xA1U), "vdi rejected resize keeps data");
    check(img_io_resize(&io, 0U) == IMG_STATUS_INVALID_ARGUMENT, "vdi resize rejects zero size");
    check(io.size_bytes == kDiskSize, "vdi zero resize keeps size_bytes");
    check(
        img_io_resize(&io, 262145ULL * 1024ULL * 1024ULL) == IMG_STATUS_UNSUPPORTED,
        "vdi resize rejects layout offset change");
    check(io.size_bytes == kDiskSize, "vdi layout-shift resize keeps size_bytes");
    check(vdi_file_get_info(&io, &info) == IMG_STATUS_OK, "vdi layout-shift info");
    check(info.blocks_in_image == 4U && info.blocks_allocated == 1U, "vdi layout-shift keeps geometry");
    check(block_is(&io, 0U, 0xA1U), "vdi layout-shift keeps data");
    img_io_close(&io);

    options.has_create_disk_size = 1;
    options.create_disk_size_bytes = kDiskSize;
    options.has_create_image_type = 1;
    options.create_image_type = VDI_IMAGE_TYPE_FIXED;
    check(
        open_vdi_options(fixed_file.text(), IMG_OPEN_FLAG_MUST_CREATE, &options, &io) == IMG_STATUS_OK,
        "vdi creates fixed resize image");
    check(write_block(&io, 0U, 0xC3U), "vdi fixed resize writes block 0");
    check(write_block(&io, 3U, 0xD4U), "vdi fixed resize writes block 3");
    check(img_io_resize(&io, 6ULL * kBlockSize) == IMG_STATUS_OK, "vdi fixed expands to 6 MiB");
    check(io.size_bytes == 6ULL * kBlockSize, "vdi fixed expand size");
    check(vdi_file_get_info(&io, &info) == IMG_STATUS_OK, "vdi fixed expand info");
    check(info.blocks_in_image == 6U && info.blocks_allocated == 6U, "vdi fixed expand geometry");
    check(info.host_size_bytes == 2U * kBlockSize + 6ULL * kBlockSize, "vdi fixed expand host size");
    check(block_is(&io, 0U, 0xC3U) && block_is(&io, 3U, 0xD4U), "vdi fixed expand keeps data");
    check(block_is(&io, 4U, 0U) && block_is(&io, 5U, 0U), "vdi fixed expanded blocks read zero");
    check(img_io_flush(&io) == IMG_STATUS_OK, "vdi fixed expand flush");
    img_io_close(&io);
    check(
        open_vdi(fixed_file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "vdi reopens expanded fixed image");
    check(block_is(&io, 5U, 0U) && block_is(&io, 0U, 0xC3U), "vdi fixed expanded content survives reopen");
    check(img_io_resize(&io, 2ULL * kBlockSize) == IMG_STATUS_OK, "vdi fixed shrinks to 2 MiB");
    check(io.size_bytes == 2ULL * kBlockSize, "vdi fixed shrink size");
    check(vdi_file_get_info(&io, &info) == IMG_STATUS_OK, "vdi fixed shrink info");
    check(info.blocks_in_image == 2U && info.blocks_allocated == 2U, "vdi fixed shrink geometry");
    check(info.host_size_bytes == 2U * kBlockSize + 2ULL * kBlockSize, "vdi fixed shrink host size");
    check(block_is(&io, 0U, 0xC3U), "vdi fixed shrink keeps block 0");
    check(img_io_resize(&io, 1000U) == IMG_STATUS_INVALID_ARGUMENT, "vdi fixed resize rejects non-sector size");
    check(io.size_bytes == 2ULL * kBlockSize, "vdi fixed rejected resize keeps size");
    check(img_io_flush(&io) == IMG_STATUS_OK, "vdi fixed shrink flush");
    img_io_close(&io);
    check(
        open_vdi(fixed_file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "vdi reopens shrunk fixed image");
    check(io.size_bytes == 2ULL * kBlockSize && block_is(&io, 0U, 0xC3U), "vdi shrunk fixed image survives reopen");
    img_io_close(&io);
}

void test_read_only()
{
    TempFile file("vdi-readonly", ".vdi");
    img_io io{};
    std::uint8_t byte = 0U;

    check(
        open_vdi(file.text(), IMG_OPEN_FLAG_MUST_CREATE, kDiskSize, &io) == IMG_STATUS_OK,
        "vdi creates read-only test image");
    check(write_block(&io, 0U, 0x99U), "vdi read-only test writes block");
    check(img_io_flush(&io) == IMG_STATUS_OK, "vdi read-only test flush");
    img_io_close(&io);

    check(
        open_vdi(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY, 0U, &io) ==
            IMG_STATUS_OK,
        "vdi opens read-only");
    check(block_is(&io, 0U, 0x99U), "vdi read-only read succeeds");
    check(img_io_write_at(&io, 0U, &byte, 1U) == IMG_STATUS_UNSUPPORTED, "vdi read-only rejects write");
    check(img_io_fill_range(&io, 0U, 1U, 0U) == IMG_STATUS_UNSUPPORTED, "vdi read-only rejects fill");
    check(img_io_resize(&io, 2ULL * kBlockSize) == IMG_STATUS_UNSUPPORTED, "vdi read-only rejects resize");
    check(img_io_flush(&io) == IMG_STATUS_OK, "vdi read-only flush succeeds");
    img_io_close(&io);
}

} // namespace

int main()
{
    test_descriptor();
    test_dynamic_create_and_io();
    test_fixed_and_custom_layout();
    test_uuids_and_repair();
    test_fixed_repair_and_rejects();
    test_discard_and_compact();
    test_resize_dynamic();
    test_resize_invalid_and_fixed();
    test_read_only();
    run_journal_tests();
    return test_report();
}
