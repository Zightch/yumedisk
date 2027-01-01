#include "test_util.h"
#include "journal_tests.h"

#include "internal.h"

#include <algorithm>
#include <array>
#include <set>
#include <string>
#include <vector>

extern "C" const img_plugin_desc* yumedisk_img_plugin_entry(void);

namespace {

constexpr std::uint32_t kBlockSize = 1024U * 1024U;
constexpr std::uint64_t kDiskSize = 4ULL * kBlockSize;
constexpr std::uint64_t kOffsetBmap = 1ULL * kBlockSize;

img_status open_vdi_result(
    const std::string& path,
    std::uint32_t flags,
    std::uint64_t create_size,
    img_instance* io,
    img_open_result* result)
{
    img_open_request request{};

    request.path = path.c_str();
    request.open_flags = flags;
    request.create_size_bytes = create_size;
    result->struct_size = static_cast<std::uint32_t>(sizeof(*result));
    result->image_state = IMG_IMAGE_STATE_UNKNOWN;
    return yumedisk_img_plugin_entry()->open(&request, io, result);
}

img_status open_vdi(
    const std::string& path,
    std::uint32_t flags,
    std::uint64_t create_size,
    img_instance* io)
{
    img_open_result result{};

    return open_vdi_result(path, flags, create_size, io, &result);
}

img_status open_vdi_options(
    const std::string& path,
    std::uint32_t flags,
    vdi_file_options* options,
    img_instance* io)
{
    return vdi_open_with_options(path.c_str(), flags, options, io);
}

std::vector<std::uint8_t> read_bytes(img_instance* io, std::uint64_t offset, std::size_t length)
{
    std::vector<std::uint8_t> data(length, 0U);

    if (byteio_read_at(&io->io, offset, data.data(), data.size()) != BYTEIO_STATUS_OK) {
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

bool write_block(img_instance* io, std::uint64_t block_index, std::uint8_t value)
{
    const std::vector<std::uint8_t> data = make_block(value);

    return byteio_write_at(&io->io, block_index * kBlockSize, data.data(), data.size()) == BYTEIO_STATUS_OK;
}

bool block_is(img_instance* io, std::uint64_t block_index, std::uint8_t value)
{
    return all_equal(read_bytes(io, block_index * kBlockSize, kBlockSize), value);
}

bool patch_u32(const std::string& path, std::uint64_t offset, std::uint32_t value)
{
    unsigned char raw[4];

    vdi_write_le32(raw, value);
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

void test_creation_boundaries()
{
    TempFile file("vdi-create", ".vdi");
    img_instance io{};
    check(open_vdi(file.text(), IMG_OPEN_FLAG_ALLOW_CREATE, 0U, &io) == IMG_STATUS_INVALID_ARGUMENT,
          "missing capacity rejected before ALLOW_CREATE");
    check(open_vdi(file.text(), IMG_OPEN_FLAG_MUST_CREATE, 513U, &io) == IMG_STATUS_INVALID_ARGUMENT,
          "misaligned capacity rejected before MUST_CREATE");
    check(!std::filesystem::exists(file.path()), "invalid creation leaves no file");
    check(open_vdi(file.text(), IMG_OPEN_FLAG_ALLOW_CREATE, kDiskSize, &io) == IMG_STATUS_OK,
          "valid ALLOW_CREATE creates VDI");
    img_instance_close(&io);
    check(open_vdi(file.text(), IMG_OPEN_FLAG_MUST_CREATE, 0U, &io) == IMG_STATUS_ALREADY_EXISTS,
          "existing image takes priority over missing creation parameters");
    check(open_vdi(file.text(), IMG_OPEN_FLAG_ALLOW_CREATE, 0U, &io) == IMG_STATUS_OK,
          "existing image needs no creation parameters");
    img_instance_close(&io);

    std::set<std::array<unsigned char, 16>> seen;
    std::array<unsigned char, 16> id{};
    for (int i = 0; i < 16384; ++i) {
        vdi_uuid_generate(id.data());
        seen.insert(id);
    }
    check(seen.size() == 16384U, "reusing the same UUID buffer produces distinct IDs");
}

void test_dynamic_create_and_io()
{
    TempFile file("vdi-dynamic", ".vdi");
    img_instance io{};
    vdi_file_info info{};
    std::vector<std::uint8_t> data;

    check(
        open_vdi(file.text(), IMG_OPEN_FLAG_MUST_CREATE, kDiskSize, &io) == IMG_STATUS_OK,
        "vdi creates a dynamic 4 MiB disk");
    check(io.io.size_bytes == kDiskSize, "vdi dynamic size_bytes");
    check(vdi_file_get_info(&io, &info) == IMG_STATUS_OK, "vdi dynamic get info");
    check(info.image_type == VDI_IMAGE_TYPE_NORMAL, "vdi default image type is dynamic");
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
        byteio_fill_range(&io.io, kBlockSize * 2U, 4096U, 0x5AU) == BYTEIO_STATUS_OK,
        "vdi fill_range allocates block 2");
    data = read_bytes(&io, kBlockSize * 2U, 4096U);
    check(all_equal(data, 0x5AU), "vdi fill_range data matches");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi flush succeeds");
    img_instance_close(&io);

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
        byteio_write_at(&io.io, kDiskSize, &data[0], 1U) == BYTEIO_STATUS_OUT_OF_RANGE,
        "vdi write at end is rejected");
    check(io.io.size_bytes == kDiskSize, "vdi rejected write does not resize");
    check(
        byteio_read_at(&io.io, kDiskSize - 1U, &data[0], 2U) == BYTEIO_STATUS_OUT_OF_RANGE,
        "vdi read crossing end is rejected");
    check(
        byteio_fill_range(&io.io, kDiskSize, 1U, 0U) == BYTEIO_STATUS_OUT_OF_RANGE,
        "vdi fill at end is rejected");
    img_instance_close(&io);
}

void test_fixed_and_custom_layout()
{
    TempFile fixed_file("vdi-fixed", ".vdi");
    TempFile extra_file("vdi-extra", ".vdi");
    img_instance io{};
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
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi fixed flush");
    img_instance_close(&io);

    check(
        open_vdi(fixed_file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "vdi reopens fixed disk");
    check(block_is(&io, 0U, 0xC3U), "vdi fixed reopened block 0");
    check(block_is(&io, 3U, 0xD4U), "vdi fixed reopened block 3");
    img_instance_close(&io);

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
            byteio_write_at(&io.io, 512U * 1024U - 4096U, data.data(), data.size()) == BYTEIO_STATUS_OK,
            "vdi custom layout writes across block boundary");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi custom layout flush");
    }
    img_instance_close(&io);
    check(
        open_vdi(extra_file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "vdi reopens custom layout");
    {
        std::vector<std::uint8_t> data = read_bytes(&io, 512U * 1024U - 4096U, 8192U);

        check(all_equal(data, 0x6BU), "vdi custom layout data survives reopen");
    }
    img_instance_close(&io);
}

void test_uuids_and_repair()
{
    TempFile file("vdi-uuid", ".vdi");
    TempFile repair_file("vdi-repair", ".vdi");
    img_instance io{};
    vdi_uuid_set uuids{};
    vdi_uuid_set before{};
    vdi_uuid_set after{};
    vdi_repair_result result{};

    check(
        open_vdi(file.text(), IMG_OPEN_FLAG_MUST_CREATE, kDiskSize, &io) == IMG_STATUS_OK,
        "vdi creates uuid test image");
    check(vdi_file_get_uuids(&io, &uuids) == IMG_STATUS_OK, "vdi get uuids");
    check(!vdi_uuid_is_zero(uuids.create_uuid), "vdi image uuid is nonzero");
    check(!vdi_uuid_is_zero(uuids.modify_uuid), "vdi modify uuid is nonzero");
    check(vdi_uuid_is_zero(uuids.linkage_uuid), "vdi link uuid starts zero");
    check(vdi_uuid_is_zero(uuids.parent_modify_uuid), "vdi parent uuid starts zero");

    for (std::size_t index = 0U; index < 16U; ++index) {
        uuids.create_uuid[index] = static_cast<std::uint8_t>(index + 1U);
        uuids.modify_uuid[index] = static_cast<std::uint8_t>(0x20U + index);
        uuids.linkage_uuid[index] = static_cast<std::uint8_t>(0x40U + index);
        uuids.parent_modify_uuid[index] = static_cast<std::uint8_t>(0x60U + index);
    }
    check(vdi_file_set_uuids(&io, &uuids) == IMG_STATUS_OK, "vdi set uuids");
    check(vdi_file_get_uuids(&io, &before) == IMG_STATUS_OK, "vdi get uuids after set");
    check(std::memcmp(&before, &uuids, sizeof(uuids)) == 0, "vdi set uuids round trips");

    check(
        vdi_file_regenerate_uuids(&io, VDI_UUID_REGENERATE_CREATE | VDI_UUID_REGENERATE_MODIFY) ==
            IMG_STATUS_OK,
        "vdi regenerates image and modify uuids");
    check(vdi_file_get_uuids(&io, &after) == IMG_STATUS_OK, "vdi get uuids after regenerate");
    check(std::memcmp(after.create_uuid, before.create_uuid, 16U) != 0, "vdi image uuid changed");
    check(std::memcmp(after.modify_uuid, before.modify_uuid, 16U) != 0, "vdi modify uuid changed");
    check(std::memcmp(after.linkage_uuid, before.linkage_uuid, 16U) == 0, "vdi link uuid unchanged");

    std::memset(after.create_uuid, 0, sizeof(after.create_uuid));
    std::memset(after.modify_uuid, 0, sizeof(after.modify_uuid));
    std::memset(after.linkage_uuid, 0, sizeof(after.linkage_uuid));
    std::memset(after.parent_modify_uuid, 0, sizeof(after.parent_modify_uuid));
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
    check(!vdi_uuid_is_zero(after.create_uuid), "vdi repair restores image uuid");
    check(!vdi_uuid_is_zero(after.modify_uuid), "vdi repair restores modify uuid");

    after.linkage_uuid[0] = 0xAAU;
    after.parent_modify_uuid[0] = 0xBBU;
    check(vdi_file_set_uuids(&io, &after) == IMG_STATUS_OK, "vdi sets base linkage");
    check(
        vdi_file_check_and_repair(&io, VDI_REPAIR_CLEAR_BASE_LINKAGE, &result) == IMG_STATUS_OK,
        "vdi clears base linkage");
    check(
        (result.applied_flags & VDI_REPAIR_CLEAR_BASE_LINKAGE) != 0U,
        "vdi repair reports cleared linkage");
    check(vdi_file_get_uuids(&io, &after) == IMG_STATUS_OK, "vdi get uuids after linkage repair");
    check(vdi_uuid_is_zero(after.linkage_uuid) && vdi_uuid_is_zero(after.parent_modify_uuid), "vdi linkage cleared");
    img_instance_close(&io);

    check(
        open_vdi(repair_file.text(), IMG_OPEN_FLAG_MUST_CREATE, kDiskSize, &io) == IMG_STATUS_OK,
        "vdi creates safe-repair open image");
    img_instance_close(&io);
    {
        unsigned char zero[16] = { 0U };
        unsigned char dirty[16];

        std::memset(dirty, 0x55, sizeof(dirty));
        check(
            patch_bytes(
                repair_file.text(),
                VDI_PRE_HEADER_SIZE + VDI_HEADER_OFFSET_UUID_CREATE,
                zero,
                sizeof(zero)),
            "vdi zeroes image uuid on disk");
        check(
            patch_bytes(
                repair_file.text(),
                VDI_PRE_HEADER_SIZE + VDI_HEADER_OFFSET_UUID_LINKAGE,
                dirty,
                sizeof(dirty)),
            "vdi dirties link uuid on disk");
    }
    {
        img_open_result open_result{};
        unsigned char create_before[16] = {0};
        unsigned char linkage_before[16] = {0};

        check(
            open_vdi_result(
                repair_file.text(),
                IMG_OPEN_FLAG_OPEN_EXISTING,
                0U,
                &io,
                &open_result) == IMG_STATUS_LAYOUT_ERROR &&
                open_result.image_state == IMG_IMAGE_STATE_REPAIRABLE,
            "vdi reports repairable uuid damage without SAFE_REPAIR");
        check(
            open_vdi_result(
                repair_file.text(),
                IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY |
                    IMG_OPEN_FLAG_SAFE_REPAIR,
                0U,
                &io,
                &open_result) == IMG_STATUS_UNSUPPORTED &&
                open_result.image_state == IMG_IMAGE_STATE_REPAIRABLE,
            "vdi read-only SAFE_REPAIR reports repairable uuid damage");
        check(
            read_file_at(
                repair_file.text(),
                VDI_PRE_HEADER_SIZE + VDI_HEADER_OFFSET_UUID_CREATE,
                create_before,
                sizeof(create_before)) &&
                vdi_uuid_is_zero(create_before),
            "vdi failed repair opens leave image uuid unchanged");
        check(
            read_file_at(
                repair_file.text(),
                VDI_PRE_HEADER_SIZE + VDI_HEADER_OFFSET_UUID_LINKAGE,
                linkage_before,
                sizeof(linkage_before)) &&
                linkage_before[0] == 0x55U,
            "vdi failed repair opens leave linkage uuid unchanged");
    }
    check(
        open_vdi(
            repair_file.text(),
            IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
            0U,
            &io) == IMG_STATUS_OK,
        "vdi open with safe repair succeeds");
    check(vdi_file_get_uuids(&io, &after) == IMG_STATUS_OK, "vdi get uuids after open repair");
    check(!vdi_uuid_is_zero(after.create_uuid), "vdi open repair restores image uuid");
    check(vdi_uuid_is_zero(after.linkage_uuid), "vdi open repair clears link uuid");
    img_instance_close(&io);
}

void test_fixed_repair_and_rejects()
{
    TempFile fixed_file("vdi-fixed-repair", ".vdi");
    img_instance io{};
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
    {
        vdi_file_context* context = nullptr;

        check(vdi_get_context(&io, &context) == IMG_STATUS_OK, "vdi gets fixed repair context");
        context->block_map[0] = 1U;
        context->block_map[1] = 0U;
        check(
            vdi_file_check_and_repair(&io, VDI_REPAIR_FIXED_BLOCK_MAP, &result) == IMG_STATUS_OK,
            "vdi repairs fixed block map");
        check(
            (result.applied_flags & VDI_REPAIR_FIXED_BLOCK_MAP) != 0U,
            "vdi repair reports fixed block map");
        check(read_u32_file(fixed_file.text(), kOffsetBmap + 0U) == 0U, "vdi fixed map entry 0 restored");
        check(read_u32_file(fixed_file.text(), kOffsetBmap + 4U) == 1U, "vdi fixed map entry 1 restored");
    }
    img_instance_close(&io);

    entry0 = 1U;
    entry1 = 0U;
    check(patch_u32(fixed_file.text(), kOffsetBmap + 0U, entry0), "vdi swaps fixed map entry 0");
    check(patch_u32(fixed_file.text(), kOffsetBmap + 4U, entry1), "vdi swaps fixed map entry 1");
    {
        img_open_result open_result{};

        check(
            open_vdi_result(
                fixed_file.text(),
                IMG_OPEN_FLAG_OPEN_EXISTING,
                0U,
                &io,
                &open_result) == IMG_STATUS_LAYOUT_ERROR &&
                open_result.image_state == IMG_IMAGE_STATE_REPAIRABLE,
            "vdi reports repairable fixed block map without SAFE_REPAIR");
        check(
            read_u32_file(fixed_file.text(), kOffsetBmap + 0U) == entry0 &&
                read_u32_file(fixed_file.text(), kOffsetBmap + 4U) == entry1,
            "vdi plain open leaves fixed block map unchanged");
        check(
            open_vdi_result(
                fixed_file.text(),
                IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY |
                    IMG_OPEN_FLAG_SAFE_REPAIR,
                0U,
                &io,
                &open_result) == IMG_STATUS_UNSUPPORTED &&
                open_result.image_state == IMG_IMAGE_STATE_REPAIRABLE,
            "vdi read-only SAFE_REPAIR reports repairable fixed map");
        check(
            read_u32_file(fixed_file.text(), kOffsetBmap + 0U) == entry0 &&
                read_u32_file(fixed_file.text(), kOffsetBmap + 4U) == entry1,
            "vdi read-only SAFE_REPAIR leaves fixed block map unchanged");
        check(
            open_vdi_result(
                fixed_file.text(),
                IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                0U,
                &io,
                &open_result) == IMG_STATUS_OK &&
                open_result.image_state == IMG_IMAGE_STATE_CLEAN,
            "vdi SAFE_REPAIR repairs fixed block map on open");
        check(read_u32_file(fixed_file.text(), kOffsetBmap + 0U) == 0U, "vdi fixed map entry 0 restored on open");
        check(read_u32_file(fixed_file.text(), kOffsetBmap + 4U) == 1U, "vdi fixed map entry 1 restored on open");
    }
    img_instance_close(&io);

    {
        TempFile dup("vdi-dup", ".vdi");
        TempFile out_of_range("vdi-range", ".vdi");
        TempFile truncated("vdi-trunc", ".vdi");
        TempFile layout("vdi-layout", ".vdi");

        check(
            open_vdi(dup.text(), IMG_OPEN_FLAG_MUST_CREATE, kDiskSize, &io) == IMG_STATUS_OK,
            "vdi creates duplicate-map image");
        check(write_block(&io, 0U, 0x11U) && write_block(&io, 1U, 0x22U), "vdi writes duplicate-map blocks");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi flushes duplicate-map image");
        img_instance_close(&io);
        check(patch_u32(dup.text(), kOffsetBmap + 4U, 0U), "vdi makes duplicate block map entry");
        check(
            open_vdi(dup.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_LAYOUT_ERROR,
            "vdi rejects duplicate block map entry");

        check(
            open_vdi(out_of_range.text(), IMG_OPEN_FLAG_MUST_CREATE, kDiskSize, &io) == IMG_STATUS_OK,
            "vdi creates out-of-range image");
        check(write_block(&io, 0U, 0x11U), "vdi writes out-of-range image block");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi flushes out-of-range image");
        img_instance_close(&io);
        check(patch_u32(out_of_range.text(), kOffsetBmap + 0U, 99U), "vdi makes out-of-range block map entry");
        check(
            open_vdi(out_of_range.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_LAYOUT_ERROR,
            "vdi rejects out-of-range block map entry");

        check(
            open_vdi(truncated.text(), IMG_OPEN_FLAG_MUST_CREATE, kDiskSize, &io) == IMG_STATUS_OK,
            "vdi creates truncated image");
        check(write_block(&io, 0U, 0x11U), "vdi writes truncated image block");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi flushes truncated image");
        img_instance_close(&io);
        check(resize_host_file(truncated.text(), 2U * kBlockSize), "vdi truncates host file");
        check(
            open_vdi(truncated.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_LAYOUT_ERROR,
            "vdi rejects truncated host file");

        check(
            open_vdi(layout.text(), IMG_OPEN_FLAG_MUST_CREATE, kDiskSize, &io) == IMG_STATUS_OK,
            "vdi creates layout-dirty image");
        img_instance_close(&io);
        check(patch_header_u32(layout.text(), VDI_HEADER_OFFSET_OFFSET_DATA, 3U * kBlockSize), "vdi dirties offset_data");
        check(
            open_vdi(layout.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_LAYOUT_ERROR,
            "vdi rejects dirty layout offset");

        {
            img_open_result open_result{};

            check(
                open_vdi_result(dup.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io, &open_result) ==
                        IMG_STATUS_LAYOUT_ERROR &&
                    open_result.image_state == IMG_IMAGE_STATE_UNREPAIRABLE,
                "vdi duplicate block map is unrepatriable");
            check(
                open_vdi_result(
                    dup.text(),
                    IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                    0U,
                    &io,
                    &open_result) == IMG_STATUS_LAYOUT_ERROR &&
                    open_result.image_state == IMG_IMAGE_STATE_UNREPAIRABLE,
                "vdi duplicate block map is unrepatriable with SAFE_REPAIR");
        }
    }
}

void test_open_result_matrix()
{
    TempFile clean("vdi-result-clean", ".vdi");
    TempFile missing("vdi-result-create", ".vdi");
    TempFile read_only_file("vdi-result-ro", ".vdi");
    img_instance io{};
    img_open_result result{};

    check(
        open_vdi_result(clean.text(), IMG_OPEN_FLAG_MUST_CREATE, kDiskSize, &io, &result) ==
                IMG_STATUS_OK &&
            result.image_state == IMG_IMAGE_STATE_CLEAN,
        "vdi create reports clean");
    img_instance_close(&io);
    check(
        open_vdi_result(clean.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io, &result) ==
                IMG_STATUS_OK &&
            result.image_state == IMG_IMAGE_STATE_CLEAN,
        "vdi clean open reports clean");
    img_instance_close(&io);
    check(
        open_vdi_result(
            clean.text(),
            IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
            0U,
            &io,
            &result) == IMG_STATUS_OK &&
            result.image_state == IMG_IMAGE_STATE_CLEAN,
        "vdi writable SAFE_REPAIR on clean image reports clean");
    img_instance_close(&io);
    check(
        open_vdi_result(
            clean.text(),
            IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY |
                IMG_OPEN_FLAG_SAFE_REPAIR,
            0U,
            &io,
            &result) == IMG_STATUS_OK &&
            result.image_state == IMG_IMAGE_STATE_CLEAN,
        "vdi read-only SAFE_REPAIR on clean image reports clean");
    check(byteio_write_at(&io.io, 0U, "x", 1U) == BYTEIO_STATUS_READ_ONLY,
        "vdi read-only SAFE_REPAIR still rejects writes");
    img_instance_close(&io);
    check(
        open_vdi_result(
            clean.text(),
            IMG_OPEN_FLAG_MUST_CREATE | IMG_OPEN_FLAG_SAFE_REPAIR,
            kDiskSize,
            &io,
            &result) == IMG_STATUS_UNSUPPORTED &&
            result.image_state == IMG_IMAGE_STATE_UNKNOWN,
        "vdi MUST_CREATE with SAFE_REPAIR rejects existing file");
    check(
        open_vdi_result(
            missing.text(),
            IMG_OPEN_FLAG_MUST_CREATE | IMG_OPEN_FLAG_SAFE_REPAIR,
            kDiskSize,
            &io,
            &result) == IMG_STATUS_UNSUPPORTED &&
            result.image_state == IMG_IMAGE_STATE_UNKNOWN,
        "vdi MUST_CREATE with SAFE_REPAIR returns unsupported");
    check(!std::filesystem::exists(missing.path()),
        "vdi MUST_CREATE with SAFE_REPAIR creates no file");
    check(
        open_vdi_result(missing.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io, &result) ==
                IMG_STATUS_NOT_FOUND &&
            result.image_state == IMG_IMAGE_STATE_UNKNOWN,
        "vdi missing file reports unknown");
    check(
        open_vdi_result(
            missing.text(),
            IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY | IMG_OPEN_FLAG_SAFE_REPAIR,
            0U,
            &io,
            &result) == IMG_STATUS_NOT_FOUND &&
            result.image_state == IMG_IMAGE_STATE_UNKNOWN,
        "vdi read-only SAFE_REPAIR on missing file reports unknown");

    check(
        open_vdi(read_only_file.text(), IMG_OPEN_FLAG_MUST_CREATE, kDiskSize, &io) == IMG_STATUS_OK,
        "vdi creates read-only result image");
    img_instance_close(&io);
    check(
        open_vdi_result(
            read_only_file.text(),
            IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY,
            0U,
            &io,
            &result) == IMG_STATUS_OK &&
            result.image_state == IMG_IMAGE_STATE_CLEAN,
        "vdi plain read-only open reports clean");
    img_instance_close(&io);
}

void test_discard_and_compact()
{
    TempFile file("vdi-discard", ".vdi");
    TempFile fixed_file("vdi-discard-fixed", ".vdi");
    TempFile compact_file("vdi-compact", ".vdi");
    img_instance io{};
    vdi_file_info info{};
    vdi_file_options options{};

    check(
        open_vdi(file.text(), IMG_OPEN_FLAG_MUST_CREATE, kDiskSize, &io) == IMG_STATUS_OK,
        "vdi creates discard image");
    check(write_block(&io, 0U, 0xA1U), "vdi discard writes block 0");
    check(write_block(&io, 1U, 0xB2U), "vdi discard writes block 1");
    check(write_block(&io, 2U, 0xC3U), "vdi discard writes block 2");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi discard flush before discard");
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
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi discard flush");
    img_instance_close(&io);

    check(
        open_vdi(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "vdi reopens discarded image");
    check(block_is(&io, 1U, 0U), "vdi discarded block stays zero after reopen");
    check(block_is(&io, 2U, 0xC3U), "vdi kept block survives discard");
    img_instance_close(&io);

    options.has_create_disk_size = 1;
    options.create_disk_size_bytes = kDiskSize;
    options.has_create_image_type = 1;
    options.create_image_type = VDI_IMAGE_TYPE_FIXED;
    check(
        open_vdi_options(fixed_file.text(), IMG_OPEN_FLAG_MUST_CREATE, &options, &io) == IMG_STATUS_OK,
        "vdi creates fixed discard image");
    check(vdi_file_discard_range(&io, 0U, kBlockSize) == IMG_STATUS_UNSUPPORTED, "vdi fixed rejects discard");
    check(vdi_file_compact(&io) == IMG_STATUS_UNSUPPORTED, "vdi fixed rejects compact");
    img_instance_close(&io);

    check(
        open_vdi(compact_file.text(), IMG_OPEN_FLAG_MUST_CREATE, kDiskSize, &io) == IMG_STATUS_OK,
        "vdi creates compact image");
    check(write_block(&io, 0U, 0xA1U), "vdi compact writes block 0");
    check(write_block(&io, 1U, 0xB2U), "vdi compact writes block 1");
    check(write_block(&io, 2U, 0xC3U), "vdi compact writes block 2");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi compact flush before patch");
    img_instance_close(&io);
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
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi compact flush");
    img_instance_close(&io);
    check(
        open_vdi(compact_file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "vdi reopens compacted image");
    check(block_is(&io, 0U, 0xC3U) && block_is(&io, 2U, 0xA1U), "vdi compact content survives reopen");
    img_instance_close(&io);
}

void test_resize_dynamic()
{
    TempFile file("vdi-resize-dyn", ".vdi");
    TempFile remap_file("vdi-resize-remap", ".vdi");
    img_instance io{};
    vdi_file_info info{};

    check(
        open_vdi(file.text(), IMG_OPEN_FLAG_MUST_CREATE, kDiskSize, &io) == IMG_STATUS_OK,
        "vdi creates dynamic resize image");
    check(write_block(&io, 0U, 0xA1U), "vdi resize writes block 0");
    check(write_block(&io, 1U, 0xB2U), "vdi resize writes block 1");
    check(write_block(&io, 3U, 0xD4U), "vdi resize writes block 3");
    check(img_instance_resize(&io, 6ULL * kBlockSize) == IMG_STATUS_OK, "vdi dynamic expands to 6 MiB");
    check(io.io.size_bytes == 6ULL * kBlockSize, "vdi dynamic expand updates size_bytes");
    check(vdi_file_get_info(&io, &info) == IMG_STATUS_OK, "vdi dynamic expand info");
    check(info.disk_size_bytes == 6ULL * kBlockSize, "vdi dynamic expand disk size");
    check(info.blocks_in_image == 6U, "vdi dynamic expand blocks_in_image");
    check(info.blocks_allocated == 3U, "vdi dynamic expand keeps allocated count");
    check(block_is(&io, 0U, 0xA1U) && block_is(&io, 1U, 0xB2U) && block_is(&io, 3U, 0xD4U), "vdi dynamic expand keeps data");
    check(block_is(&io, 4U, 0U) && block_is(&io, 5U, 0U), "vdi dynamic expanded blocks read zero");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi dynamic expand flush");
    img_instance_close(&io);

    check(
        open_vdi(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "vdi reopens expanded dynamic image");
    check(io.io.size_bytes == 6ULL * kBlockSize, "vdi expanded size survives reopen");
    check(block_is(&io, 3U, 0xD4U) && block_is(&io, 5U, 0U), "vdi expanded content survives reopen");
    check(img_instance_resize(&io, 2ULL * kBlockSize) == IMG_STATUS_OK, "vdi dynamic shrinks to 2 MiB");
    check(io.io.size_bytes == 2ULL * kBlockSize, "vdi dynamic shrink updates size_bytes");
    check(vdi_file_get_info(&io, &info) == IMG_STATUS_OK, "vdi dynamic shrink info");
    check(info.blocks_in_image == 2U, "vdi dynamic shrink blocks_in_image");
    check(info.blocks_allocated == 2U, "vdi dynamic shrink frees dropped blocks");
    check(info.host_size_bytes == 2U * kBlockSize + 2U * kBlockSize, "vdi dynamic shrink host size");
    check(block_is(&io, 0U, 0xA1U) && block_is(&io, 1U, 0xB2U), "vdi dynamic shrink keeps kept blocks");
    {
        std::uint8_t byte = 0U;

        check(byteio_read_at(&io.io, 2ULL * kBlockSize, &byte, 1U) == BYTEIO_STATUS_OUT_OF_RANGE, "vdi dynamic shrink rejects read past new size");
    }
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi dynamic shrink flush");
    img_instance_close(&io);
    check(
        open_vdi(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "vdi reopens shrunk dynamic image");
    check(io.io.size_bytes == 2ULL * kBlockSize, "vdi shrunk size survives reopen");
    check(block_is(&io, 0U, 0xA1U), "vdi shrunk data survives reopen");
    img_instance_close(&io);

    check(
        open_vdi(remap_file.text(), IMG_OPEN_FLAG_MUST_CREATE, kDiskSize, &io) == IMG_STATUS_OK,
        "vdi creates remap resize image");
    check(write_block(&io, 1U, 0xB2U), "vdi remap writes logical block 1 first");
    check(write_block(&io, 0U, 0xA1U), "vdi remap writes logical block 0 second");
    check(img_instance_resize(&io, 1ULL * kBlockSize) == IMG_STATUS_OK, "vdi shrinks to one block with remap");
    check(io.io.size_bytes == 1ULL * kBlockSize, "vdi remap shrink size");
    check(vdi_file_get_info(&io, &info) == IMG_STATUS_OK, "vdi remap shrink info");
    check(info.blocks_in_image == 1U, "vdi remap blocks_in_image");
    check(info.blocks_allocated == 1U, "vdi remap blocks_allocated");
    check(block_is(&io, 0U, 0xA1U), "vdi remap preserves kept block data");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi remap flush");
    img_instance_close(&io);
    check(
        open_vdi(remap_file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "vdi reopens remapped image");
    check(block_is(&io, 0U, 0xA1U), "vdi remap data survives reopen");
    img_instance_close(&io);
}

void test_resize_invalid_and_fixed()
{
    TempFile file("vdi-resize-invalid", ".vdi");
    TempFile fixed_file("vdi-resize-fixed", ".vdi");
    img_instance io{};
    vdi_file_info info{};
    vdi_file_options options{};

    check(
        open_vdi(file.text(), IMG_OPEN_FLAG_MUST_CREATE, kDiskSize, &io) == IMG_STATUS_OK,
        "vdi creates invalid-resize image");
    check(write_block(&io, 0U, 0xA1U), "vdi invalid-resize writes block 0");
    check(img_instance_resize(&io, 1000U) == IMG_STATUS_INVALID_ARGUMENT, "vdi resize rejects non-sector size");
    check(io.io.size_bytes == kDiskSize, "vdi rejected resize keeps size_bytes");
    check(block_is(&io, 0U, 0xA1U), "vdi rejected resize keeps data");
    check(img_instance_resize(&io, 0U) == IMG_STATUS_INVALID_ARGUMENT, "vdi resize rejects zero size");
    check(io.io.size_bytes == kDiskSize, "vdi zero resize keeps size_bytes");
    check(
        img_instance_resize(&io, 262145ULL * 1024ULL * 1024ULL) == IMG_STATUS_UNSUPPORTED,
        "vdi resize rejects layout offset change");
    check(io.io.size_bytes == kDiskSize, "vdi layout-shift resize keeps size_bytes");
    check(vdi_file_get_info(&io, &info) == IMG_STATUS_OK, "vdi layout-shift info");
    check(info.blocks_in_image == 4U && info.blocks_allocated == 1U, "vdi layout-shift keeps geometry");
    check(block_is(&io, 0U, 0xA1U), "vdi layout-shift keeps data");
    img_instance_close(&io);

    options.has_create_disk_size = 1;
    options.create_disk_size_bytes = kDiskSize;
    options.has_create_image_type = 1;
    options.create_image_type = VDI_IMAGE_TYPE_FIXED;
    check(
        open_vdi_options(fixed_file.text(), IMG_OPEN_FLAG_MUST_CREATE, &options, &io) == IMG_STATUS_OK,
        "vdi creates fixed resize image");
    check(write_block(&io, 0U, 0xC3U), "vdi fixed resize writes block 0");
    check(write_block(&io, 3U, 0xD4U), "vdi fixed resize writes block 3");
    check(img_instance_resize(&io, 6ULL * kBlockSize) == IMG_STATUS_OK, "vdi fixed expands to 6 MiB");
    check(io.io.size_bytes == 6ULL * kBlockSize, "vdi fixed expand size");
    check(vdi_file_get_info(&io, &info) == IMG_STATUS_OK, "vdi fixed expand info");
    check(info.blocks_in_image == 6U && info.blocks_allocated == 6U, "vdi fixed expand geometry");
    check(info.host_size_bytes == 2U * kBlockSize + 6ULL * kBlockSize, "vdi fixed expand host size");
    check(block_is(&io, 0U, 0xC3U) && block_is(&io, 3U, 0xD4U), "vdi fixed expand keeps data");
    check(block_is(&io, 4U, 0U) && block_is(&io, 5U, 0U), "vdi fixed expanded blocks read zero");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi fixed expand flush");
    img_instance_close(&io);
    check(
        open_vdi(fixed_file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "vdi reopens expanded fixed image");
    check(block_is(&io, 5U, 0U) && block_is(&io, 0U, 0xC3U), "vdi fixed expanded content survives reopen");
    check(img_instance_resize(&io, 2ULL * kBlockSize) == IMG_STATUS_OK, "vdi fixed shrinks to 2 MiB");
    check(io.io.size_bytes == 2ULL * kBlockSize, "vdi fixed shrink size");
    check(vdi_file_get_info(&io, &info) == IMG_STATUS_OK, "vdi fixed shrink info");
    check(info.blocks_in_image == 2U && info.blocks_allocated == 2U, "vdi fixed shrink geometry");
    check(info.host_size_bytes == 2U * kBlockSize + 2ULL * kBlockSize, "vdi fixed shrink host size");
    check(block_is(&io, 0U, 0xC3U), "vdi fixed shrink keeps block 0");
    check(img_instance_resize(&io, 1000U) == IMG_STATUS_INVALID_ARGUMENT, "vdi fixed resize rejects non-sector size");
    check(io.io.size_bytes == 2ULL * kBlockSize, "vdi fixed rejected resize keeps size");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi fixed shrink flush");
    img_instance_close(&io);
    check(
        open_vdi(fixed_file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "vdi reopens shrunk fixed image");
    check(io.io.size_bytes == 2ULL * kBlockSize && block_is(&io, 0U, 0xC3U), "vdi shrunk fixed image survives reopen");
    img_instance_close(&io);
}

void test_read_only()
{
    TempFile file("vdi-readonly", ".vdi");
    img_instance io{};
    std::uint8_t byte = 0U;

    check(
        open_vdi(file.text(), IMG_OPEN_FLAG_MUST_CREATE, kDiskSize, &io) == IMG_STATUS_OK,
        "vdi creates read-only test image");
    check(write_block(&io, 0U, 0x99U), "vdi read-only test writes block");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi read-only test flush");
    img_instance_close(&io);

    check(
        open_vdi(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY, 0U, &io) ==
            IMG_STATUS_OK,
        "vdi opens read-only");
    check(block_is(&io, 0U, 0x99U), "vdi read-only read succeeds");
    check(byteio_write_at(&io.io, 0U, &byte, 1U) == BYTEIO_STATUS_READ_ONLY, "vdi read-only rejects write");
    check(byteio_fill_range(&io.io, 0U, 1U, 0U) == BYTEIO_STATUS_READ_ONLY, "vdi read-only rejects fill");
    check(img_instance_resize(&io, 2ULL * kBlockSize) == IMG_STATUS_UNSUPPORTED, "vdi read-only rejects resize");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi read-only flush succeeds");
    img_instance_close(&io);
}

constexpr std::uint64_t kDiffDiskSize = 8ULL * kBlockSize;

std::vector<std::uint8_t> read_file_all(const std::string& path)
{
    const std::uint64_t size = file_size_of(path);
    std::vector<std::uint8_t> data(static_cast<std::size_t>(size), 0U);

    if ((size != 0U) && !read_file_at(path, 0U, data.data(), data.size())) {
        data.clear();
    }
    return data;
}

std::uint32_t header_u32(const std::string& path, std::uint64_t field_offset)
{
    return read_u32_file(path, VDI_PRE_HEADER_SIZE + field_offset);
}

bool patch_header_bytes(
    const std::string& path,
    std::uint64_t field_offset,
    const void* data,
    std::size_t length)
{
    return patch_bytes(path, VDI_PRE_HEADER_SIZE + field_offset, data, length);
}

bool write_range(img_instance* io, std::uint64_t offset, std::uint32_t length, std::uint8_t value)
{
    std::vector<std::uint8_t> data(length, value);

    return byteio_write_at(&io->io, offset, data.data(), data.size()) == BYTEIO_STATUS_OK;
}

bool fill_range(img_instance* io, std::uint64_t offset, std::uint64_t length, std::uint8_t value)
{
    return byteio_fill_range(&io->io, offset, length, value) == BYTEIO_STATUS_OK;
}

bool range_is(img_instance* io, std::uint64_t offset, std::uint64_t length, std::uint8_t value)
{
    return all_equal(read_bytes(io, offset, static_cast<std::size_t>(length)), value);
}

img_status create_base_io(const std::string& path, std::uint64_t disk_size, img_instance* io)
{
    vdi_file_options options{};

    options.has_create_disk_size = 1;
    options.create_disk_size_bytes = disk_size;
    return vdi_open_with_options(path.c_str(), IMG_OPEN_FLAG_MUST_CREATE, &options, io);
}

img_status open_diff(
    const std::string& parent_path,
    const std::string& child_path,
    std::uint64_t disk_size,
    img_instance* io)
{
    vdi_file_options options{};

    if (disk_size != 0U) {
        options.has_create_disk_size = 1;
        options.create_disk_size_bytes = disk_size;
    }
    options.has_create_image_type = 1;
    options.create_image_type = VDI_IMAGE_TYPE_DIFF;
    options.has_create_parent_path = 1;
    options.create_parent_path = parent_path.c_str();
    return vdi_open_with_options(child_path.c_str(), IMG_OPEN_FLAG_MUST_CREATE, &options, io);
}

img_status create_diff_uuid(
    const std::string& child_path,
    std::uint64_t disk_size,
    std::uint32_t block_size,
    const std::uint8_t parent_image[16],
    const std::uint8_t parent_modify[16],
    img_instance* io)
{
    vdi_file_options options{};

    options.has_create_disk_size = 1;
    options.create_disk_size_bytes = disk_size;
    options.has_create_image_type = 1;
    options.create_image_type = VDI_IMAGE_TYPE_DIFF;
    options.has_create_parent_image_uuid = 1;
    std::memcpy(options.create_parent_image_uuid, parent_image, 16U);
    options.has_create_parent_modify_uuid = 1;
    std::memcpy(options.create_parent_modify_uuid, parent_modify, 16U);
    if (block_size != 0U) {
        options.has_create_block_size = 1;
        options.create_block_size_bytes = block_size;
    }
    return vdi_open_with_options(child_path.c_str(), IMG_OPEN_FLAG_MUST_CREATE, &options, io);
}

bool write_base_blocks(const std::string& path, const std::vector<std::uint8_t>& values)
{
    img_instance io{};
    bool ok;

    if (create_base_io(path, static_cast<std::uint64_t>(values.size()) * kBlockSize, &io) != IMG_STATUS_OK) {
        return false;
    }
    ok = true;
    for (std::size_t index = 0U; ok && (index < values.size()); ++index) {
        if (values[index] != 0U) {
            ok = write_block(&io, index, values[index]);
        }
    }
    if (ok) {
        ok = byteio_flush(&io.io) == BYTEIO_STATUS_OK;
    }
    img_instance_close(&io);
    return ok;
}

bool get_file_uuids(const std::string& path, vdi_uuid_set* uuids)
{
    img_instance io{};
    bool ok;

    if (open_vdi(
            path,
            IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY,
            0U,
            &io) != IMG_STATUS_OK) {
        return false;
    }
    ok = vdi_file_get_uuids(&io, uuids) == IMG_STATUS_OK;
    img_instance_close(&io);
    return ok;
}

bool set_file_uuids(const std::string& path, const vdi_uuid_set& uuids)
{
    img_instance io{};
    bool ok;

    if (open_vdi(path, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) != IMG_STATUS_OK) {
        return false;
    }
    ok = vdi_file_set_uuids(&io, &uuids) == IMG_STATUS_OK;
    img_instance_close(&io);
    return ok;
}

std::uint32_t block_map_entry(const std::string& path, std::uint32_t block_index)
{
    const std::uint32_t offset_bmap = header_u32(path, VDI_HEADER_OFFSET_OFFSET_BMAP);

    return read_u32_file(
        path,
        static_cast<std::uint64_t>(offset_bmap) +
            static_cast<std::uint64_t>(block_index) * 4U);
}

bool rewrite_vdi_layout(
    const std::string& path,
    std::uint32_t header_size,
    std::uint32_t offset_bmap,
    std::uint32_t offset_data)
{
    unsigned char raw_header[VDI_HEADER_SIZE_UINT32];
    std::uint32_t old_bmap;
    std::uint32_t blocks;
    std::uint32_t map_bytes;
    std::vector<std::uint8_t> map;
    std::vector<std::uint8_t> padded(VDI_SECTOR_SIZE, 0U);
    std::error_code error;

    if (!read_file_at(path, VDI_PRE_HEADER_SIZE, raw_header, sizeof(raw_header))) {
        return false;
    }
    old_bmap = vdi_read_le32(raw_header + VDI_HEADER_OFFSET_OFFSET_BMAP);
    blocks = vdi_read_le32(raw_header + VDI_HEADER_OFFSET_BLOCKS_IN_IMAGE);
    map_bytes = blocks * static_cast<std::uint32_t>(sizeof(std::uint32_t));
    if (map_bytes > padded.size()) {
        return false;
    }
    map.resize(map_bytes);
    if (!read_file_at(path, old_bmap, map.data(), map.size())) {
        return false;
    }

    vdi_write_le32(raw_header + VDI_HEADER_OFFSET_HEADER_SIZE, header_size);
    vdi_write_le32(raw_header + VDI_HEADER_OFFSET_OFFSET_BMAP, offset_bmap);
    vdi_write_le32(raw_header + VDI_HEADER_OFFSET_OFFSET_DATA, offset_data);
    if (header_size == VDI_HEADER_SIZE_LEGACY) {
        std::memset(raw_header + VDI_HEADER_OFFSET_LCHS_CYLINDERS, 0, 16U);
    }
    if (!write_file_at(path, VDI_PRE_HEADER_SIZE, raw_header, sizeof(raw_header))) {
        return false;
    }
    std::memcpy(padded.data(), map.data(), map.size());
    if (!write_file_at(path, offset_bmap, padded.data(), padded.size())) {
        return false;
    }
    std::filesystem::resize_file(path, offset_data, error);
    return !error;
}

void test_standard_layouts_and_types()
{
    TempFile legacy("vdi-legacy384", ".vdi");
    TempFile qemu("vdi-qemu", ".vdi");
    TempFile aligned("vdi-aligned", ".vdi");
    img_instance io{};
    vdi_file_info info{};

    check(create_base_io(legacy.text(), kDiskSize, &io) == IMG_STATUS_OK, "vdi creates legacy layout source");
    img_instance_close(&io);
    check(
        rewrite_vdi_layout(legacy.text(), VDI_HEADER_SIZE_LEGACY, 512U, 1024U),
        "vdi rewrites image to 384 byte header at 512 aligned offsets");
    check(
        open_vdi(legacy.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "vdi opens 384 byte header image");
    check(
        vdi_file_get_info(&io, &info) == IMG_STATUS_OK && info.blocks_in_image == 4U,
        "vdi 384 header geometry");
    check(block_is(&io, 0U, 0U), "vdi 384 header unallocated block reads zero");
    check(write_block(&io, 0U, 0x7AU), "vdi 384 header writes block");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi 384 header flush");
    img_instance_close(&io);
    check(
        open_vdi(legacy.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "vdi reopens 384 byte header image");
    check(block_is(&io, 0U, 0x7AU), "vdi 384 header data survives reopen");
    img_instance_close(&io);
    check(
        header_u32(legacy.text(), VDI_HEADER_OFFSET_HEADER_SIZE) == VDI_HEADER_SIZE_LEGACY,
        "vdi 384 header size stays 384 after flush");

    check(create_base_io(qemu.text(), kDiskSize, &io) == IMG_STATUS_OK, "vdi creates qemu layout source");
    img_instance_close(&io);
    check(
        rewrite_vdi_layout(qemu.text(), VDI_HEADER_SIZE_UINT32, 0x200U, 0x200U + VDI_SECTOR_SIZE),
        "vdi rewrites image to qemu offsets");
    check(
        open_vdi(qemu.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "vdi opens qemu style layout");
    check(
        vdi_file_get_info(&io, &info) == IMG_STATUS_OK && info.blocks_in_image == 4U,
        "vdi qemu layout geometry");
    check(write_block(&io, 2U, 0x3CU), "vdi qemu layout writes block");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi qemu layout flush");
    img_instance_close(&io);
    check(
        open_vdi(qemu.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "vdi reopens qemu style layout");
    check(block_is(&io, 2U, 0x3CU), "vdi qemu layout data survives reopen");
    check(
        vdi_file_get_info(&io, &info) == IMG_STATUS_OK && info.blocks_allocated == 1U,
        "vdi qemu layout allocation count");
    img_instance_close(&io);

    check(create_base_io(aligned.text(), kDiskSize, &io) == IMG_STATUS_OK, "vdi creates aligned layout source");
    img_instance_close(&io);
    check(
        rewrite_vdi_layout(aligned.text(), VDI_HEADER_SIZE_UINT32, 4096U, 4608U),
        "vdi rewrites image to non-1MiB 512 aligned offsets");
    check(
        open_vdi(aligned.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "vdi opens non-1MiB 512 aligned layout");
    check(write_block(&io, 1U, 0x4DU), "vdi non-1MiB layout writes block");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi non-1MiB layout flush");
    img_instance_close(&io);
    check(
        open_vdi(aligned.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "vdi reopens non-1MiB layout");
    check(block_is(&io, 1U, 0x4DU), "vdi non-1MiB layout data survives reopen");
    img_instance_close(&io);

    {
        TempFile undo("vdi-undo", ".vdi");
        TempFile unknown("vdi-unknown-type", ".vdi");
        TempFile diff_zero("vdi-diff-zero-link", ".vdi");
        TempFile bad_header_size("vdi-bad-header-size", ".vdi");
        TempFile bad_bmap_align("vdi-bad-bmap-align", ".vdi");
        TempFile bad_overlap("vdi-bad-overlap", ".vdi");
        TempFile bad_block_size("vdi-bad-block-size", ".vdi");

        check(create_base_io(undo.text(), kDiskSize, &io) == IMG_STATUS_OK, "vdi creates undo type source");
        img_instance_close(&io);
        check(
            patch_header_u32(undo.text(), VDI_HEADER_OFFSET_IMAGE_TYPE, VDI_IMAGE_TYPE_UNDO),
            "vdi patches image type to undo");
        check(
            open_vdi(undo.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_UNSUPPORTED,
            "vdi rejects undo image type");

        check(create_base_io(unknown.text(), kDiskSize, &io) == IMG_STATUS_OK, "vdi creates unknown type source");
        img_instance_close(&io);
        check(
            patch_header_u32(unknown.text(), VDI_HEADER_OFFSET_IMAGE_TYPE, 9U),
            "vdi patches image type to unknown");
        check(
            open_vdi(unknown.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_UNSUPPORTED,
            "vdi rejects unknown image type");

        check(create_base_io(diff_zero.text(), kDiskSize, &io) == IMG_STATUS_OK, "vdi creates diff-zero source");
        img_instance_close(&io);
        check(
            patch_header_u32(diff_zero.text(), VDI_HEADER_OFFSET_IMAGE_TYPE, VDI_IMAGE_TYPE_DIFF),
            "vdi patches image type to diff");
        check(
            open_vdi(diff_zero.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_LAYOUT_ERROR,
            "vdi rejects diff image without parent linkage");

        check(create_base_io(bad_header_size.text(), kDiskSize, &io) == IMG_STATUS_OK, "vdi creates bad header size source");
        img_instance_close(&io);
        check(
            patch_header_u32(bad_header_size.text(), VDI_HEADER_OFFSET_HEADER_SIZE, 399U),
            "vdi patches header size to 399");
        check(
            open_vdi(bad_header_size.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_LAYOUT_ERROR,
            "vdi rejects non-standard header size");

        check(create_base_io(bad_bmap_align.text(), kDiskSize, &io) == IMG_STATUS_OK, "vdi creates bad bmap align source");
        img_instance_close(&io);
        check(
            patch_header_u32(bad_bmap_align.text(), VDI_HEADER_OFFSET_OFFSET_BMAP, 513U),
            "vdi patches offset_bmap to 513");
        check(
            open_vdi(bad_bmap_align.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_LAYOUT_ERROR,
            "vdi rejects unaligned offset_bmap");

        check(create_base_io(bad_overlap.text(), kDiskSize, &io) == IMG_STATUS_OK, "vdi creates overlap source");
        img_instance_close(&io);
        check(
            patch_header_u32(bad_overlap.text(), VDI_HEADER_OFFSET_OFFSET_DATA, kOffsetBmap),
            "vdi patches offset_data over block map");
        check(
            open_vdi(bad_overlap.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_LAYOUT_ERROR,
            "vdi rejects block map and data overlap");

        check(create_base_io(bad_block_size.text(), kDiskSize, &io) == IMG_STATUS_OK, "vdi creates bad block size source");
        img_instance_close(&io);
        check(
            patch_header_u32(bad_block_size.text(), VDI_HEADER_OFFSET_BLOCK_SIZE, 512U),
            "vdi patches block size to 512");
        check(
            open_vdi(bad_block_size.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_LAYOUT_ERROR,
            "vdi rejects block size below standard range");
    }
}

void test_diff_read_and_cow()
{
    TempDir dir("vdi-diff-cow");
    const std::string parent_path = (dir.path() / "base.vdi").string();
    const std::string child_path = (dir.path() / "child.vdi").string();
    const std::vector<std::uint8_t> parent_values = {
        0x11U, 0x22U, 0x33U, 0x44U, 0x55U, 0x66U, 0x77U, 0x88U
    };
    img_instance io{};
    vdi_file_info info{};

    check(write_base_blocks(parent_path, parent_values), "vdi diff creates parent image");
    const std::vector<std::uint8_t> parent_before = read_file_all(parent_path);
    check(
        open_diff(parent_path, child_path, kDiffDiskSize, &io) == IMG_STATUS_OK,
        "vdi creates diff child from parent path");
    check(
        vdi_file_get_info(&io, &info) == IMG_STATUS_OK && info.image_type == VDI_IMAGE_TYPE_DIFF,
        "vdi diff image type");
    check(
        info.disk_size_bytes == kDiffDiskSize && info.blocks_in_image == 8U,
        "vdi diff geometry");
    check(info.blocks_allocated == 0U, "vdi diff starts with no allocated blocks");
    for (std::size_t index = 0U; index < parent_values.size(); ++index) {
        check(block_is(&io, index, parent_values[index]), "vdi diff free block reads parent data");
    }

    check(write_block(&io, 0U, 0U), "vdi diff full zero write to free block");
    check(block_is(&io, 0U, 0U), "vdi diff full zero write reads zero");
    check(
        vdi_file_get_info(&io, &info) == IMG_STATUS_OK && info.blocks_allocated == 0U,
        "vdi diff full zero write does not allocate");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi diff flush after zero block");
    check(block_map_entry(child_path, 0U) == VDI_BLOCK_ZERO, "vdi diff full zero write sets ZERO entry");

    check(write_block(&io, 1U, 0xA1U), "vdi diff full non-zero write to free block");
    check(block_is(&io, 1U, 0xA1U), "vdi diff full non-zero write reads child data");
    check(
        vdi_file_get_info(&io, &info) == IMG_STATUS_OK && info.blocks_allocated == 1U,
        "vdi diff full non-zero write allocates");

    check(write_range(&io, 2ULL * kBlockSize + 100U, 4096U, 0x5AU), "vdi diff partial write to free block");
    check(range_is(&io, 2ULL * kBlockSize, 100U, 0x33U), "vdi diff partial write keeps parent prefix");
    check(range_is(&io, 2ULL * kBlockSize + 100U, 4096U, 0x5AU), "vdi diff partial write data");
    check(
        range_is(&io, 2ULL * kBlockSize + 4196U, kBlockSize - 4196U, 0x33U),
        "vdi diff partial write keeps parent suffix");

    check(fill_range(&io, 3ULL * kBlockSize + 2048U, 512U, 0x6BU), "vdi diff partial fill to free block");
    check(range_is(&io, 3ULL * kBlockSize, 2048U, 0x44U), "vdi diff partial fill keeps parent prefix");
    check(range_is(&io, 3ULL * kBlockSize + 2048U, 512U, 0x6BU), "vdi diff partial fill data");
    check(
        range_is(&io, 3ULL * kBlockSize + 2560U, kBlockSize - 2560U, 0x44U),
        "vdi diff partial fill keeps parent suffix");

    check(write_range(&io, 4ULL * kBlockSize + 512U, 1024U, 0U), "vdi diff partial zero write to free block");
    check(range_is(&io, 4ULL * kBlockSize, 512U, 0x55U), "vdi diff partial zero write keeps parent prefix");
    check(range_is(&io, 4ULL * kBlockSize + 512U, 1024U, 0U), "vdi diff partial zero write range is zero");
    check(
        range_is(&io, 4ULL * kBlockSize + 1536U, kBlockSize - 1536U, 0x55U),
        "vdi diff partial zero write keeps parent suffix");

    check(fill_range(&io, 5ULL * kBlockSize + 1024U, 1024U, 0U), "vdi diff partial zero fill to free block");
    check(range_is(&io, 5ULL * kBlockSize, 1024U, 0x66U), "vdi diff partial zero fill keeps parent prefix");
    check(range_is(&io, 5ULL * kBlockSize + 1024U, 1024U, 0U), "vdi diff partial zero fill range is zero");
    check(
        range_is(&io, 5ULL * kBlockSize + 2048U, kBlockSize - 2048U, 0x66U),
        "vdi diff partial zero fill keeps parent suffix");

    check(block_is(&io, 6U, 0x77U) && block_is(&io, 7U, 0x88U), "vdi diff untouched blocks still read parent");
    check(
        vdi_file_get_info(&io, &info) == IMG_STATUS_OK && info.blocks_allocated == 5U,
        "vdi diff cow allocation count");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi diff cow flush");
    img_instance_close(&io);

    check(read_file_all(parent_path) == parent_before, "vdi diff writes leave parent bytes unchanged");

    check(
        open_vdi(child_path, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "vdi diff reopens child");
    check(block_is(&io, 0U, 0U), "vdi diff reopened zero block");
    check(block_is(&io, 1U, 0xA1U), "vdi diff reopened child block");
    check(
        range_is(&io, 2ULL * kBlockSize, 100U, 0x33U) &&
            range_is(&io, 2ULL * kBlockSize + 100U, 4096U, 0x5AU),
        "vdi diff reopened partial write");
    check(
        range_is(&io, 3ULL * kBlockSize, 2048U, 0x44U) &&
            range_is(&io, 3ULL * kBlockSize + 2048U, 512U, 0x6BU),
        "vdi diff reopened partial fill");
    check(
        range_is(&io, 4ULL * kBlockSize, 512U, 0x55U) &&
            range_is(&io, 4ULL * kBlockSize + 512U, 1024U, 0U),
        "vdi diff reopened partial zero write");
    check(
        range_is(&io, 5ULL * kBlockSize, 1024U, 0x66U) &&
            range_is(&io, 5ULL * kBlockSize + 1024U, 1024U, 0U),
        "vdi diff reopened partial zero fill");
    check(block_is(&io, 6U, 0x77U) && block_is(&io, 7U, 0x88U), "vdi diff reopened parent blocks");
    check(
        vdi_file_get_info(&io, &info) == IMG_STATUS_OK && info.blocks_allocated == 5U,
        "vdi diff reopened allocation count");
    img_instance_close(&io);

    check(read_file_all(parent_path) == parent_before, "vdi diff reopen leaves parent bytes unchanged");
}

void test_diff_chain_and_errors()
{
    {
        TempDir dir("vdi-diff-chain");
        const std::string base = (dir.path() / "base.vdi").string();
        const std::string child = (dir.path() / "child.vdi").string();
        const std::string grand = (dir.path() / "grand.vdi").string();
        const std::string sibling = (dir.path() / "sibling.vdi").string();
        const std::vector<std::uint8_t> base_values = {0xA0U, 0xB0U, 0xC0U, 0xD0U};
        img_instance io{};

        check(write_base_blocks(base, base_values), "vdi chain creates base");
        const std::vector<std::uint8_t> base_before = read_file_all(base);
        check(open_diff(base, child, 0U, &io) == IMG_STATUS_OK, "vdi chain creates child");
        check(write_block(&io, 1U, 0x11U), "vdi chain writes child block");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi chain child flush");
        img_instance_close(&io);
        const std::vector<std::uint8_t> child_before = read_file_all(child);

        check(open_diff(child, grand, 0U, &io) == IMG_STATUS_OK, "vdi chain creates grandchild");
        check(write_block(&io, 2U, 0x22U), "vdi chain writes grandchild block");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi chain grandchild flush");
        img_instance_close(&io);

        check(open_diff(base, sibling, 0U, &io) == IMG_STATUS_OK, "vdi chain creates sibling");
        check(write_block(&io, 0U, 0x33U), "vdi chain writes sibling block");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi chain sibling flush");
        img_instance_close(&io);

        for (int round = 0; round < 3; ++round) {
            check(
                open_vdi(grand, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
                "vdi chain opens grandchild");
            check(block_is(&io, 0U, 0xA0U), "vdi chain grandchild reads base block");
            check(block_is(&io, 1U, 0x11U), "vdi chain grandchild reads child block");
            check(block_is(&io, 2U, 0x22U), "vdi chain grandchild reads own block");
            check(block_is(&io, 3U, 0xD0U), "vdi chain grandchild reads base tail block");
            img_instance_close(&io);
        }

        check(
            open_vdi(sibling, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
            "vdi chain opens sibling");
        check(
            block_is(&io, 0U, 0x33U) && block_is(&io, 1U, 0xB0U) &&
                block_is(&io, 2U, 0xC0U) && block_is(&io, 3U, 0xD0U),
            "vdi chain sibling reads own and parent blocks");
        img_instance_close(&io);

        check(read_file_all(base) == base_before, "vdi chain leaves base bytes unchanged");
        check(read_file_all(child) == child_before, "vdi chain leaves child bytes unchanged");
    }

    {
        TempDir dir("vdi-diff-missing");
        const std::string base = (dir.path() / "base.vdi").string();
        const std::string child = (dir.path() / "child.vdi").string();
        const std::vector<std::uint8_t> base_values = {0xA0U, 0U, 0U, 0U};
        img_instance io{};
        std::error_code error;

        check(write_base_blocks(base, base_values), "vdi missing parent creates base");
        check(open_diff(base, child, 0U, &io) == IMG_STATUS_OK, "vdi missing parent creates child");
        img_instance_close(&io);
        std::filesystem::remove(base, error);
        check(!error, "vdi missing parent removes base file");
        check(
            open_vdi(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_NOT_FOUND,
            "vdi rejects diff with missing parent");
    }

    {
        TempDir dir("vdi-diff-unknown-uuid");
        const std::string child = (dir.path() / "child.vdi").string();
        unsigned char parent_image[16];
        unsigned char parent_modify[16];
        img_instance io{};

        std::memset(parent_image, 0x91, sizeof(parent_image));
        std::memset(parent_modify, 0x92, sizeof(parent_modify));
        check(
            create_diff_uuid(child, kDiskSize, kBlockSize, parent_image, parent_modify, &io) == IMG_STATUS_OK,
            "vdi creates diff with unknown parent uuid");
        {
            std::uint8_t byte = 0U;

            check(
                byteio_read_at(&io.io, 0U, &byte, 1U) == BYTEIO_STATUS_IO_ERROR,
                "vdi rejects reading diff with missing parent");
        }
        img_instance_close(&io);
        check(
            open_vdi(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_NOT_FOUND,
            "vdi rejects diff whose parent uuid is absent");
    }

    {
        TempDir dir("vdi-diff-modify-mismatch");
        const std::string base = (dir.path() / "base.vdi").string();
        const std::string child = (dir.path() / "child.vdi").string();
        const std::string child_zero = (dir.path() / "child-zero.vdi").string();
        const std::vector<std::uint8_t> base_values = {0xA0U, 0xB0U, 0U, 0U};
        img_instance io{};
        vdi_uuid_set uuids{};

        check(write_base_blocks(base, base_values), "vdi mismatch creates base");
        check(open_diff(base, child, 0U, &io) == IMG_STATUS_OK, "vdi mismatch creates child");
        img_instance_close(&io);

        check(get_file_uuids(base, &uuids), "vdi mismatch reads base uuids");
        uuids.modify_uuid[0] = static_cast<std::uint8_t>(uuids.modify_uuid[0] ^ 0xFFU);
        check(set_file_uuids(base, uuids), "vdi mismatch changes base modify uuid");
        check(
            open_vdi(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_LAYOUT_ERROR,
            "vdi rejects diff with parent modify uuid mismatch");

        check(open_diff(base, child_zero, 0U, &io) == IMG_STATUS_OK, "vdi mismatch creates zero-parent-modify child");
        img_instance_close(&io);
        check(get_file_uuids(child_zero, &uuids), "vdi mismatch reads child uuids");
        std::memset(uuids.parent_modify_uuid, 0, sizeof(uuids.parent_modify_uuid));
        check(set_file_uuids(child_zero, uuids), "vdi mismatch zeroes child parent modify uuid");
        check(get_file_uuids(base, &uuids), "vdi mismatch rereads base uuids");
        uuids.modify_uuid[0] = static_cast<std::uint8_t>(uuids.modify_uuid[0] ^ 0x5AU);
        check(set_file_uuids(base, uuids), "vdi mismatch changes base modify uuid again");
        check(
            open_vdi(child_zero, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
            "vdi matches parent by image uuid when parent modify uuid is zero");
        check(block_is(&io, 0U, 0xA0U), "vdi zero parent modify child reads parent");
        img_instance_close(&io);
    }

    {
        TempDir dir("vdi-diff-multi");
        const std::string base = (dir.path() / "base.vdi").string();
        const std::string copy = (dir.path() / "base-copy.vdi").string();
        const std::string child = (dir.path() / "child.vdi").string();
        const std::vector<std::uint8_t> base_values = {0xA0U, 0U, 0U, 0U};
        img_instance io{};

        check(write_base_blocks(base, base_values), "vdi multi candidate creates base");
        check(open_diff(base, child, 0U, &io) == IMG_STATUS_OK, "vdi multi candidate creates child");
        img_instance_close(&io);
        check(copy_file_to(base, std::filesystem::path(copy)), "vdi multi candidate copies parent");
        check(
            open_vdi(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_LAYOUT_ERROR,
            "vdi rejects diff with multiple parent candidates");
    }

    {
        TempDir dir("vdi-diff-cycle");
        const std::string base = (dir.path() / "base.vdi").string();
        const std::string child = (dir.path() / "child.vdi").string();
        const std::vector<std::uint8_t> base_values = {0xA0U, 0U, 0U, 0U};
        img_instance io{};
        vdi_uuid_set child_uuids{};

        check(write_base_blocks(base, base_values), "vdi cycle creates base");
        check(open_diff(base, child, 0U, &io) == IMG_STATUS_OK, "vdi cycle creates child");
        img_instance_close(&io);
        check(get_file_uuids(child, &child_uuids), "vdi cycle reads child uuids");
        check(
            patch_header_u32(base, VDI_HEADER_OFFSET_IMAGE_TYPE, VDI_IMAGE_TYPE_DIFF),
            "vdi cycle patches base to diff");
        check(
            patch_header_bytes(base, VDI_HEADER_OFFSET_UUID_LINKAGE, child_uuids.create_uuid, 16U),
            "vdi cycle links base to child");
        check(
            patch_header_bytes(base, VDI_HEADER_OFFSET_UUID_PARENT_MODIFY, child_uuids.modify_uuid, 16U),
            "vdi cycle sets base parent modify");
        check(
            open_vdi(base, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_LAYOUT_ERROR,
            "vdi rejects parent chain cycle");
    }

    {
        TempDir dir("vdi-diff-capacity");
        TempDir other("vdi-diff-capacity-child");
        const std::string base = (dir.path() / "base.vdi").string();
        const std::string child_size = (dir.path() / "child-size.vdi").string();
        const std::string child_block = (dir.path() / "child-block.vdi").string();
        const std::string child_size_orig = (other.path() / "child-size.vdi").string();
        const std::string child_block_orig = (other.path() / "child-block.vdi").string();
        const std::vector<std::uint8_t> base_values(8U, 0U);
        img_instance io{};
        vdi_uuid_set base_uuids{};

        check(write_base_blocks(base, base_values), "vdi capacity mismatch creates parent");
        check(get_file_uuids(base, &base_uuids), "vdi capacity mismatch reads parent uuids");
        check(
            create_diff_uuid(
                child_size_orig,
                kDiskSize,
                kBlockSize,
                base_uuids.create_uuid,
                base_uuids.modify_uuid,
                &io) == IMG_STATUS_OK,
            "vdi capacity mismatch creates smaller child");
        img_instance_close(&io);
        check(
            copy_file_to(child_size_orig, std::filesystem::path(child_size)),
            "vdi capacity mismatch places smaller child next to parent");
        check(
            open_vdi(child_size, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_LAYOUT_ERROR,
            "vdi rejects diff whose capacity differs from parent");
        check(
            create_diff_uuid(
                child_block_orig,
                kDiffDiskSize,
                512U * 1024U,
                base_uuids.create_uuid,
                base_uuids.modify_uuid,
                &io) == IMG_STATUS_OK,
            "vdi capacity mismatch creates child with different block size");
        img_instance_close(&io);
        check(
            copy_file_to(child_block_orig, std::filesystem::path(child_block)),
            "vdi capacity mismatch places block-size child next to parent");
        check(
            open_vdi(child_block, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_LAYOUT_ERROR,
            "vdi rejects diff whose block size differs from parent");
    }
}

void test_diff_create_variants()
{
    TempDir dir("vdi-diff-create");
    const std::string base = (dir.path() / "base.vdi").string();
    const std::string child_uuid = (dir.path() / "child-uuid.vdi").string();
    const std::string child_derive = (dir.path() / "child-derive.vdi").string();
    const std::string child_bad = (dir.path() / "child-bad.vdi").string();
    const std::vector<std::uint8_t> base_values = {0x77U, 0x88U, 0U, 0U};
    img_instance io{};
    vdi_file_info info{};
    vdi_uuid_set base_uuids{};

    check(write_base_blocks(base, base_values), "vdi diff create variants parent");
    check(get_file_uuids(base, &base_uuids), "vdi diff create variants read parent uuids");
    check(
        create_diff_uuid(
            child_uuid,
            kDiskSize,
            kBlockSize,
            base_uuids.create_uuid,
            base_uuids.modify_uuid,
            &io) == IMG_STATUS_OK,
        "vdi creates diff child from explicit parent uuids");
    check(block_is(&io, 0U, 0x77U) && block_is(&io, 1U, 0x88U), "vdi uuid created diff reads parent");
    img_instance_close(&io);

    check(open_diff(base, child_derive, 0U, &io) == IMG_STATUS_OK, "vdi creates diff child deriving size from parent");
    check(
        vdi_file_get_info(&io, &info) == IMG_STATUS_OK && info.disk_size_bytes == kDiskSize,
        "vdi derived diff size matches parent");
    check(block_is(&io, 0U, 0x77U), "vdi derived diff reads parent");
    img_instance_close(&io);

    check(
        open_diff(base, child_bad, kDiffDiskSize, &io) == IMG_STATUS_LAYOUT_ERROR,
        "vdi diff creation rejects size mismatch with parent");

    {
        vdi_file_options options{};
        TempFile no_parent("vdi-diff-no-parent", ".vdi");
        TempFile normal_parent("vdi-normal-parent", ".vdi");
        TempFile undo_file("vdi-undo-create", ".vdi");

        options.has_create_disk_size = 1;
        options.create_disk_size_bytes = kDiskSize;
        options.has_create_image_type = 1;
        options.create_image_type = VDI_IMAGE_TYPE_DIFF;
        check(
            open_vdi_options(no_parent.text(), IMG_OPEN_FLAG_MUST_CREATE, &options, &io) ==
                IMG_STATUS_INVALID_ARGUMENT,
            "vdi rejects diff creation without parent");

        memset(&options, 0, sizeof(options));
        options.has_create_disk_size = 1;
        options.create_disk_size_bytes = kDiskSize;
        options.has_create_image_type = 1;
        options.create_image_type = VDI_IMAGE_TYPE_NORMAL;
        options.has_create_parent_path = 1;
        options.create_parent_path = base.c_str();
        check(
            open_vdi_options(normal_parent.text(), IMG_OPEN_FLAG_MUST_CREATE, &options, &io) ==
                IMG_STATUS_INVALID_ARGUMENT,
            "vdi rejects base creation with parent options");

        memset(&options, 0, sizeof(options));
        options.has_create_disk_size = 1;
        options.create_disk_size_bytes = kDiskSize;
        options.has_create_image_type = 1;
        options.create_image_type = VDI_IMAGE_TYPE_UNDO;
        check(
            open_vdi_options(undo_file.text(), IMG_OPEN_FLAG_MUST_CREATE, &options, &io) ==
                IMG_STATUS_UNSUPPORTED,
            "vdi rejects undo creation");
    }
}

void test_diff_repair_protection()
{
    TempDir dir("vdi-diff-repair");
    const std::string base = (dir.path() / "base.vdi").string();
    const std::string child = (dir.path() / "child.vdi").string();
    const std::vector<std::uint8_t> base_values = {0xA0U, 0xB0U, 0U, 0U};
    img_instance io{};
    vdi_uuid_set before{};
    vdi_uuid_set after{};
    vdi_repair_result result{};

    check(write_base_blocks(base, base_values), "vdi diff repair creates base");
    check(open_diff(base, child, 0U, &io) == IMG_STATUS_OK, "vdi diff repair creates child");
    check(write_block(&io, 1U, 0x11U), "vdi diff repair writes child block");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi diff repair flush");
    img_instance_close(&io);

    check(
        open_vdi(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "vdi diff repair opens child");
    check(vdi_file_get_uuids(&io, &before) == IMG_STATUS_OK, "vdi diff repair reads uuids before");
    check(
        vdi_file_check_and_repair(&io, VDI_REPAIR_ALL_SAFE, &result) == IMG_STATUS_OK,
        "vdi diff safe repair succeeds");
    check(
        (result.applied_flags & VDI_REPAIR_CLEAR_BASE_LINKAGE) == 0U,
        "vdi diff safe repair does not clear linkage");
    check(vdi_file_get_uuids(&io, &after) == IMG_STATUS_OK, "vdi diff repair reads uuids after");
    check(
        std::memcmp(after.linkage_uuid, before.linkage_uuid, 16U) == 0 &&
            std::memcmp(after.parent_modify_uuid, before.parent_modify_uuid, 16U) == 0,
        "vdi diff safe repair keeps parent uuids");
    check(
        vdi_file_check_and_repair(&io, VDI_REPAIR_CLEAR_BASE_LINKAGE, &result) == IMG_STATUS_OK,
        "vdi diff clear-base-linkage repair succeeds");
    check(
        (result.applied_flags & VDI_REPAIR_CLEAR_BASE_LINKAGE) == 0U,
        "vdi diff clear-base-linkage repair reports no change");
    check(vdi_file_get_uuids(&io, &after) == IMG_STATUS_OK, "vdi diff repair rereads uuids");
    check(
        std::memcmp(after.linkage_uuid, before.linkage_uuid, 16U) == 0 &&
            std::memcmp(after.parent_modify_uuid, before.parent_modify_uuid, 16U) == 0,
        "vdi diff clear-base-linkage keeps parent uuids");

    std::memset(after.create_uuid, 0, sizeof(after.create_uuid));
    check(vdi_file_set_uuids(&io, &after) == IMG_STATUS_OK, "vdi diff zeroes create uuid");
    img_instance_close(&io);

    check(
        open_vdi(
            child,
            IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
            0U,
            &io) == IMG_STATUS_OK,
        "vdi diff opens with safe repair after zero create uuid");
    check(vdi_file_get_uuids(&io, &after) == IMG_STATUS_OK, "vdi diff safe repair reads uuids");
    check(!vdi_uuid_is_zero(after.create_uuid), "vdi diff safe repair restores create uuid");
    check(
        std::memcmp(after.linkage_uuid, before.linkage_uuid, 16U) == 0 &&
            std::memcmp(after.parent_modify_uuid, before.parent_modify_uuid, 16U) == 0,
        "vdi diff safe repair keeps parent uuids when repairing create uuid");
    check(block_is(&io, 0U, 0xA0U) && block_is(&io, 1U, 0x11U), "vdi diff repaired child reads parent and child data");
    img_instance_close(&io);
}

void test_diff_discard()
{
    TempDir dir("vdi-diff-discard");
    const std::string base = (dir.path() / "base.vdi").string();
    const std::string child = (dir.path() / "child.vdi").string();
    const std::vector<std::uint8_t> values = {
        0xA0U, 0xB0U, 0xC0U, 0xD0U, 0xE0U, 0xF0U, 0x60U, 0x70U
    };
    img_instance io{};
    vdi_file_info info{};

    check(write_base_blocks(base, values), "vdi diff discard creates parent");
    const std::vector<std::uint8_t> parent_before = read_file_all(base);
    check(open_diff(base, child, kDiffDiskSize, &io) == IMG_STATUS_OK, "vdi diff discard creates child");
    check(
        write_block(&io, 0U, 0x11U) && write_block(&io, 1U, 0x22U) &&
            write_block(&io, 2U, 0x33U) && write_block(&io, 5U, 0x55U),
        "vdi diff discard writes child blocks");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi diff discard flush before discard");
    check(
        vdi_file_get_info(&io, &info) == IMG_STATUS_OK && info.blocks_allocated == 4U,
        "vdi diff discard initial allocation");

    check(
        vdi_file_discard_range(&io, 1ULL * kBlockSize, kBlockSize) == IMG_STATUS_OK,
        "vdi diff discards full allocated block");
    check(block_is(&io, 1U, 0U), "vdi diff discarded block reads zero not parent");
    check(
        vdi_file_get_info(&io, &info) == IMG_STATUS_OK && info.blocks_allocated == 3U,
        "vdi diff discard frees allocated block");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi diff discard flush after full discard");
    check(block_map_entry(child, 1U) == VDI_BLOCK_ZERO, "vdi diff full discard sets ZERO entry");

    check(
        vdi_file_discard_range(&io, 3ULL * kBlockSize + 1024U, 4096U) == IMG_STATUS_OK,
        "vdi diff partial discard on free block");
    check(range_is(&io, 3ULL * kBlockSize, 1024U, 0xD0U), "vdi diff partial discard keeps parent prefix");
    check(range_is(&io, 3ULL * kBlockSize + 1024U, 4096U, 0U), "vdi diff partial discard zeroes range");
    check(
        range_is(&io, 3ULL * kBlockSize + 5120U, kBlockSize - 5120U, 0xD0U),
        "vdi diff partial discard keeps parent suffix");
    check(
        vdi_file_get_info(&io, &info) == IMG_STATUS_OK && info.blocks_allocated == 4U,
        "vdi diff partial discard allocates copy");

    check(
        vdi_file_discard_range(&io, 1ULL * kBlockSize + 512U, 512U) == IMG_STATUS_OK,
        "vdi diff partial discard on zero block");
    check(block_is(&io, 1U, 0U), "vdi diff zero block stays zero after partial discard");
    check(
        vdi_file_get_info(&io, &info) == IMG_STATUS_OK && info.blocks_allocated == 4U,
        "vdi diff partial discard on zero block does not allocate");

    check(
        vdi_file_discard_range(&io, 4ULL * kBlockSize, kBlockSize) == IMG_STATUS_OK,
        "vdi diff discards full free block");
    check(block_is(&io, 4U, 0U), "vdi diff discarded free block reads zero not parent");
    check(
        vdi_file_get_info(&io, &info) == IMG_STATUS_OK && info.blocks_allocated == 4U,
        "vdi diff discard free block keeps allocation count");

    check(
        vdi_file_discard_range(&io, 5ULL * kBlockSize, kBlockSize) == IMG_STATUS_OK,
        "vdi diff discards second allocated block");
    check(block_is(&io, 5U, 0U), "vdi diff second discarded block reads zero not parent");
    check(
        vdi_file_get_info(&io, &info) == IMG_STATUS_OK && info.blocks_allocated == 3U,
        "vdi diff second discard frees block");
    check(block_is(&io, 0U, 0x11U) && block_is(&io, 2U, 0x33U), "vdi diff discard keeps child blocks");
    check(block_is(&io, 6U, 0x60U) && block_is(&io, 7U, 0x70U), "vdi diff discard keeps parent blocks");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi diff discard flush after all discards");
    check(
        block_map_entry(child, 4U) == VDI_BLOCK_ZERO &&
            block_map_entry(child, 5U) == VDI_BLOCK_ZERO,
        "vdi diff full discards leave ZERO entries");
    img_instance_close(&io);
    check(read_file_all(base) == parent_before, "vdi diff discard leaves parent bytes unchanged");

    check(open_vdi(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK, "vdi diff discard reopens child");
    check(
        block_is(&io, 0U, 0x11U) && block_is(&io, 1U, 0U) && block_is(&io, 2U, 0x33U),
        "vdi diff discard reopened child blocks");
    check(block_is(&io, 4U, 0U) && block_is(&io, 5U, 0U), "vdi diff discard reopened zero blocks");
    check(
        range_is(&io, 3ULL * kBlockSize, 1024U, 0xD0U) &&
            range_is(&io, 3ULL * kBlockSize + 1024U, 4096U, 0U),
        "vdi diff discard reopened partial block");
    check(block_is(&io, 6U, 0x60U) && block_is(&io, 7U, 0x70U), "vdi diff discard reopened parent blocks");
    img_instance_close(&io);
}

void test_diff_compact()
{
    TempDir dir("vdi-diff-compact");
    const std::string base = (dir.path() / "base.vdi").string();
    const std::string child = (dir.path() / "child.vdi").string();
    const std::vector<std::uint8_t> values = {
        0xA0U, 0xB0U, 0xC0U, 0xD0U, 0xE0U, 0xF0U, 0x60U, 0x70U
    };
    img_instance io{};
    vdi_file_info info{};

    check(write_base_blocks(base, values), "vdi diff compact creates parent");
    const std::vector<std::uint8_t> parent_before = read_file_all(base);
    check(open_diff(base, child, kDiffDiskSize, &io) == IMG_STATUS_OK, "vdi diff compact creates child");
    check(write_block(&io, 0U, 0xA0U), "vdi diff compact writes parent-equal block");
    check(write_block(&io, 1U, 0x11U), "vdi diff compact writes differing block 1");
    check(write_block(&io, 2U, 0x22U), "vdi diff compact writes differing block 2");
    check(write_block(&io, 3U, 0U), "vdi diff compact writes zero block 3");
    check(write_block(&io, 4U, 0x44U), "vdi diff compact writes differing block 4");
    check(write_block(&io, 5U, 0U), "vdi diff compact writes zero block 5");
    check(
        write_block(&io, 6U, 0x66U) && write_block(&io, 6U, 0U),
        "vdi diff compact writes allocated zero block 6");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi diff compact flush before compact");
    check(
        vdi_file_get_info(&io, &info) == IMG_STATUS_OK && info.blocks_allocated == 5U,
        "vdi diff compact initial allocation");

    check(vdi_file_compact(&io) == IMG_STATUS_OK, "vdi diff compacts child");
    check(
        vdi_file_get_info(&io, &info) == IMG_STATUS_OK && info.blocks_allocated == 3U,
        "vdi diff compact allocation count");
    const std::uint32_t offset_data = header_u32(child, VDI_HEADER_OFFSET_OFFSET_DATA);
    check(
        info.host_size_bytes == static_cast<std::uint64_t>(offset_data) + 3ULL * kBlockSize,
        "vdi diff compact host size");
    check(block_is(&io, 0U, 0xA0U), "vdi diff compact parent-equal block still reads parent");
    check(
        block_is(&io, 1U, 0x11U) && block_is(&io, 2U, 0x22U) && block_is(&io, 4U, 0x44U),
        "vdi diff compact keeps differing blocks");
    check(
        block_is(&io, 3U, 0U) && block_is(&io, 5U, 0U) && block_is(&io, 6U, 0U),
        "vdi diff compact zero blocks read zero");
    check(block_is(&io, 7U, 0x70U), "vdi diff compact untouched block reads parent");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi diff compact flush");
    check(block_map_entry(child, 0U) == VDI_BLOCK_FREE, "vdi diff compact converts parent-equal block to FREE");
    check(
        block_map_entry(child, 3U) == VDI_BLOCK_ZERO &&
            block_map_entry(child, 5U) == VDI_BLOCK_ZERO &&
            block_map_entry(child, 6U) == VDI_BLOCK_ZERO,
        "vdi diff compact leaves ZERO entries");
    img_instance_close(&io);
    check(read_file_all(base) == parent_before, "vdi diff compact leaves parent bytes unchanged");

    check(open_vdi(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK, "vdi diff compact reopens child");
    check(
        block_is(&io, 0U, 0xA0U) && block_is(&io, 1U, 0x11U) && block_is(&io, 2U, 0x22U),
        "vdi diff compact reopened blocks 0-2");
    check(
        block_is(&io, 3U, 0U) && block_is(&io, 4U, 0x44U) && block_is(&io, 5U, 0U),
        "vdi diff compact reopened blocks 3-5");
    check(block_is(&io, 6U, 0U) && block_is(&io, 7U, 0x70U), "vdi diff compact reopened blocks 6-7");
    check(
        vdi_file_get_info(&io, &info) == IMG_STATUS_OK && info.blocks_allocated == 3U,
        "vdi diff compact reopened allocation count");
    img_instance_close(&io);
    check(read_file_all(base) == parent_before, "vdi diff compact reopen leaves parent bytes unchanged");
}

void test_diff_resize()
{
    TempDir dir("vdi-diff-resize");
    const std::string base = (dir.path() / "base.vdi").string();
    const std::string child = (dir.path() / "child.vdi").string();
    const std::vector<std::uint8_t> base_values = {0x11U, 0x22U};
    img_instance io{};
    vdi_file_info info{};

    check(write_base_blocks(base, base_values), "vdi diff resize creates parent");
    const std::vector<std::uint8_t> parent_before = read_file_all(base);
    check(open_diff(base, child, 2ULL * kBlockSize, &io) == IMG_STATUS_OK, "vdi diff resize creates child");
    check(write_block(&io, 1U, 0x33U), "vdi diff resize writes child block");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi diff resize flush");
    check(img_instance_resize(&io, 4ULL * kBlockSize) == IMG_STATUS_UNSUPPORTED, "vdi diff resize rejects expansion");
    check(io.io.size_bytes == 2ULL * kBlockSize, "vdi diff resize rejection keeps size");
    check(block_is(&io, 0U, 0x11U) && block_is(&io, 1U, 0x33U), "vdi diff resize rejection keeps data");
    check(img_instance_resize(&io, kBlockSize) == IMG_STATUS_UNSUPPORTED, "vdi diff resize rejects shrink");
    check(io.io.size_bytes == 2ULL * kBlockSize, "vdi diff shrink rejection keeps size");
    check(img_instance_resize(&io, 2ULL * kBlockSize) == IMG_STATUS_OK, "vdi diff resize accepts same size");
    check(
        vdi_file_get_info(&io, &info) == IMG_STATUS_OK && info.blocks_in_image == 2U,
        "vdi diff resize keeps geometry");
    img_instance_close(&io);
    check(open_vdi(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK, "vdi diff resize reopens child");
    check(
        io.io.size_bytes == 2ULL * kBlockSize &&
            block_is(&io, 0U, 0x11U) && block_is(&io, 1U, 0x33U),
        "vdi diff resize reopened content");
    img_instance_close(&io);
    check(read_file_all(base) == parent_before, "vdi diff resize leaves parent bytes unchanged");
}

void test_diff_journal_recovery()
{
    {
        TempDir dir("vdi-diff-journal-zero");
        const std::string base = (dir.path() / "base.vdi").string();
        const std::string child = (dir.path() / "child.vdi").string();
        const std::vector<std::uint8_t> base_values = {0xA0U, 0xB0U, 0xC0U, 0xD0U};
        img_instance io{};
        vdi_file_context* context = nullptr;
        vdi_transaction_plan plan{};
        vdi_file_info info{};
        img_open_result result{};

        check(write_base_blocks(base, base_values), "vdi diff journal zero creates parent");
        const std::vector<std::uint8_t> parent_before = read_file_all(base);
        check(open_diff(base, child, 0U, &io) == IMG_STATUS_OK, "vdi diff journal zero creates child");
        check(
            write_block(&io, 0U, 0x11U) && write_block(&io, 1U, 0x22U),
            "vdi diff journal zero writes child blocks");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi diff journal zero flush");
        check(vdi_get_context(&io, &context) == IMG_STATUS_OK, "vdi diff journal zero gets context");
        std::vector<std::uint32_t> reverse(context->header.blocks_in_image, 0U);
        check(
            vdi_build_reverse_block_map(context, reverse.data()) == IMG_STATUS_OK,
            "vdi diff journal zero builds reverse map");
        check(vdi_plan_init(context, &plan) == IMG_STATUS_OK, "vdi diff journal zero plans");
        check(
            vdi_plan_discard_block(context, &plan, reverse.data(), 0U) == IMG_STATUS_OK,
            "vdi diff journal zero plans discard");
        check(
            vdi_plan_pack_allocated_entries(context, &plan, reverse.data()) == IMG_STATUS_OK,
            "vdi diff journal zero packs map");
        vdi_uuid_generate(plan.target_uuid_modify);
        check(
            vdi_transaction_begin(context, &plan) == IMG_STATUS_OK,
            "vdi diff journal zero writes durable journal");
        vdi_plan_free(&plan);
        img_instance_close(&io);
        check(read_file_all(base) == parent_before, "vdi diff journal zero leaves parent unchanged");
        const std::vector<std::uint8_t> child_before = read_file_all(child);

        check(
            open_vdi_result(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io, &result) ==
                    IMG_STATUS_LAYOUT_ERROR &&
                result.image_state == IMG_IMAGE_STATE_REPAIRABLE,
            "vdi diff journal zero reports repairable without SAFE_REPAIR");
        check(read_file_all(child) == child_before, "vdi diff journal zero plain open leaves child unchanged");

        check(
            open_vdi(
                child,
                IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                0U,
                &io) == IMG_STATUS_OK,
            "vdi diff journal zero reopens and recovers with SAFE_REPAIR");
        check(vdi_file_get_info(&io, &info) == IMG_STATUS_OK && info.blocks_allocated == 1U, "vdi diff journal zero recovers allocation count");
        check(block_is(&io, 0U, 0U), "vdi diff journal zero recovered discarded block reads zero");
        check(block_is(&io, 1U, 0x22U), "vdi diff journal zero recovered kept block");
        check(block_is(&io, 2U, 0xC0U), "vdi diff journal zero recovered parent block");
        img_instance_close(&io);
        check(block_map_entry(child, 0U) == VDI_BLOCK_ZERO, "vdi diff journal zero recovery leaves ZERO entry");
    }

    {
        TempDir dir("vdi-diff-journal-free");
        const std::string base = (dir.path() / "base.vdi").string();
        const std::string child = (dir.path() / "child.vdi").string();
        const std::vector<std::uint8_t> base_values = {0xA0U, 0xB0U, 0xC0U, 0xD0U};
        img_instance io{};
        vdi_file_context* context = nullptr;
        vdi_transaction_plan plan{};
        vdi_file_info info{};
        img_open_result result{};

        check(write_base_blocks(base, base_values), "vdi diff journal free creates parent");
        const std::vector<std::uint8_t> parent_before = read_file_all(base);
        check(open_diff(base, child, 0U, &io) == IMG_STATUS_OK, "vdi diff journal free creates child");
        check(
            write_block(&io, 0U, 0xA0U) && write_block(&io, 1U, 0x22U),
            "vdi diff journal free writes child blocks");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi diff journal free flush");
        check(vdi_get_context(&io, &context) == IMG_STATUS_OK, "vdi diff journal free gets context");
        std::vector<std::uint32_t> reverse(context->header.blocks_in_image, 0U);
        check(
            vdi_build_reverse_block_map(context, reverse.data()) == IMG_STATUS_OK,
            "vdi diff journal free builds reverse map");
        check(vdi_plan_init(context, &plan) == IMG_STATUS_OK, "vdi diff journal free plans");
        check(
            vdi_plan_release_block(context, &plan, reverse.data(), 0U, VDI_BLOCK_FREE) == IMG_STATUS_OK,
            "vdi diff journal free plans release to FREE");
        check(
            vdi_plan_pack_allocated_entries(context, &plan, reverse.data()) == IMG_STATUS_OK,
            "vdi diff journal free packs map");
        vdi_uuid_generate(plan.target_uuid_modify);
        check(
            vdi_transaction_begin(context, &plan) == IMG_STATUS_OK,
            "vdi diff journal free writes durable journal");
        vdi_plan_free(&plan);
        img_instance_close(&io);
        check(read_file_all(base) == parent_before, "vdi diff journal free leaves parent unchanged");
        const std::vector<std::uint8_t> child_before = read_file_all(child);

        check(
            open_vdi_result(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io, &result) ==
                    IMG_STATUS_LAYOUT_ERROR &&
                result.image_state == IMG_IMAGE_STATE_REPAIRABLE,
            "vdi diff journal free reports repairable without SAFE_REPAIR");
        check(read_file_all(child) == child_before, "vdi diff journal free plain open leaves child unchanged");

        check(
            open_vdi(
                child,
                IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                0U,
                &io) == IMG_STATUS_OK,
            "vdi diff journal free reopens and recovers with SAFE_REPAIR");
        check(vdi_file_get_info(&io, &info) == IMG_STATUS_OK && info.blocks_allocated == 1U, "vdi diff journal free recovers allocation count");
        check(block_is(&io, 0U, 0xA0U), "vdi diff journal free recovered FREE block reads parent");
        check(block_is(&io, 1U, 0x22U), "vdi diff journal free recovered kept block");
        check(block_is(&io, 2U, 0xC0U), "vdi diff journal free recovered parent block");
        img_instance_close(&io);
        check(block_map_entry(child, 0U) == VDI_BLOCK_FREE, "vdi diff journal free recovery leaves FREE entry");
    }
}

} // namespace

int main()
{
    test_descriptor();
    check_exclusive_create(open_vdi);
    test_creation_boundaries();
    test_dynamic_create_and_io();
    test_fixed_and_custom_layout();
    test_uuids_and_repair();
    test_fixed_repair_and_rejects();
    test_open_result_matrix();
    test_discard_and_compact();
    test_resize_dynamic();
    test_resize_invalid_and_fixed();
    test_read_only();
    test_standard_layouts_and_types();
    test_diff_read_and_cow();
    test_diff_chain_and_errors();
    test_diff_create_variants();
    test_diff_repair_protection();
    test_diff_discard();
    test_diff_compact();
    test_diff_resize();
    test_diff_journal_recovery();
    run_journal_tests();
    return test_report();
}
