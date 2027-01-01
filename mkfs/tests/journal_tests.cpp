#include "test_util.h"
#include "journal_tests.h"

#include "internal.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

extern "C" const img_plugin_desc* yumedisk_img_plugin_entry(void);

namespace {

constexpr std::uint32_t kBlockSize = 1024U * 1024U;
constexpr std::uint64_t kDiskSize = 4ULL * kBlockSize;

constexpr std::uint64_t kHeaderFileOffset = VDI_PRE_HEADER_SIZE;
constexpr std::uint64_t kOffsetBmapField =
    kHeaderFileOffset + VDI_HEADER_OFFSET_OFFSET_BMAP;
constexpr std::uint64_t kOffsetDataField =
    kHeaderFileOffset + VDI_HEADER_OFFSET_OFFSET_DATA;
constexpr std::uint64_t kBlockSizeField =
    kHeaderFileOffset + VDI_HEADER_OFFSET_BLOCK_SIZE;
constexpr std::uint64_t kBlockExtraField =
    kHeaderFileOffset + VDI_HEADER_OFFSET_BLOCK_EXTRA;
constexpr std::uint64_t kBlocksInImageField =
    kHeaderFileOffset + VDI_HEADER_OFFSET_BLOCKS_IN_IMAGE;
constexpr std::uint64_t kBlocksAllocatedField =
    kHeaderFileOffset + VDI_HEADER_OFFSET_BLOCKS_ALLOCATED;

img_status open_vdi_io_result(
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

img_status open_vdi_io(
    const std::string& path,
    std::uint32_t flags,
    std::uint64_t create_size,
    img_instance* io)
{
    img_open_result result{};

    return open_vdi_io_result(path, flags, create_size, io, &result);
}

img_status open_existing(const std::string& path, img_instance* io)
{
    return open_vdi_io(path, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, io);
}

img_status open_existing_result(
    const std::string& path,
    std::uint32_t flags,
    img_open_result* result,
    img_instance* io)
{
    result->struct_size = static_cast<std::uint32_t>(sizeof(*result));
    result->image_state = IMG_IMAGE_STATE_UNKNOWN;
    return open_vdi_io_result(path, flags, 0U, io, result);
}

bool patch_bytes(const std::string& path, std::uint64_t offset, const void* data, std::size_t length)
{
    return write_file_at(path, offset, data, length);
}

bool patch_u32(const std::string& path, std::uint64_t offset, std::uint32_t value)
{
    unsigned char raw[4];

    raw[0] = static_cast<unsigned char>(value & 0xffU);
    raw[1] = static_cast<unsigned char>((value >> 8U) & 0xffU);
    raw[2] = static_cast<unsigned char>((value >> 16U) & 0xffU);
    raw[3] = static_cast<unsigned char>((value >> 24U) & 0xffU);
    return patch_bytes(path, offset, raw, sizeof(raw));
}

bool read_bytes_at(const std::string& path, std::uint64_t offset, void* data, std::size_t length)
{
    return read_file_at(path, offset, data, length);
}

bool append_zero_tail(const std::string& path, std::uint64_t offset, std::uint64_t length)
{
    std::vector<unsigned char> zeros(static_cast<std::size_t>(length), 0U);

    return write_file_at(path, offset, zeros.data(), zeros.size());
}

bool write_marker_slot(
    const std::string& path,
    std::uint64_t offset,
    unsigned char first_byte)
{
    std::vector<unsigned char> slot(VDI_JOURNAL_MARKER_SIZE, 0U);

    slot[0] = first_byte;
    return patch_bytes(path, offset, slot.data(), slot.size());
}

std::uint32_t read_u32(const std::string& path, std::uint64_t offset)
{
    unsigned char raw[4] = { 0U, 0U, 0U, 0U };

    if (!read_bytes_at(path, offset, raw, sizeof(raw))) {
        return 0U;
    }
    return vdi_read_le32(raw);
}

void store_u32(unsigned char* raw, std::uint32_t value)
{
    raw[0] = static_cast<unsigned char>(value & 0xffU);
    raw[1] = static_cast<unsigned char>((value >> 8U) & 0xffU);
    raw[2] = static_cast<unsigned char>((value >> 16U) & 0xffU);
    raw[3] = static_cast<unsigned char>((value >> 24U) & 0xffU);
}

struct ImageLayout {
    std::uint32_t offset_bmap{0};
    std::uint32_t offset_data{0};
    std::uint32_t block_size{0};
    std::uint32_t block_extra{0};
    std::uint32_t blocks_in_image{0};
    std::uint32_t blocks_allocated{0};
    std::uint32_t span{0};
};

bool read_layout(const std::string& path, ImageLayout* layout)
{
    if (layout == nullptr) {
        return false;
    }
    layout->offset_bmap = read_u32(path, kOffsetBmapField);
    layout->offset_data = read_u32(path, kOffsetDataField);
    layout->block_size = read_u32(path, kBlockSizeField);
    layout->block_extra = read_u32(path, kBlockExtraField);
    layout->blocks_in_image = read_u32(path, kBlocksInImageField);
    layout->blocks_allocated = read_u32(path, kBlocksAllocatedField);
    layout->span = layout->block_size + layout->block_extra;
    return true;
}

img_status create_base_image(const std::string& path)
{
    img_instance io{};
    img_status status;
    std::vector<std::uint8_t> first(kBlockSize, 0xa1U);
    std::vector<std::uint8_t> second(kBlockSize, 0xb2U);

    status = open_vdi_io(path, IMG_OPEN_FLAG_MUST_CREATE, kDiskSize, &io);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    {
        byteio_status io_status = byteio_write_at(&io.io, 0U, first.data(), first.size());
        if (io_status == BYTEIO_STATUS_OK) {
            io_status = byteio_write_at(&io.io, kBlockSize, second.data(), second.size());
        }
        if (io_status == BYTEIO_STATUS_OK) {
            io_status = byteio_flush(&io.io);
        }
        img_instance_close(&io);
        return (io_status == BYTEIO_STATUS_OK) ? IMG_STATUS_OK : IMG_STATUS_IO_ERROR;
    }
}

bool prepare_hole_image(const std::string& path, ImageLayout* layout)
{
    const std::uint32_t free_entry = VDI_BLOCK_FREE;
    std::uint32_t block_map[4];
    unsigned char raw[16];

    if (create_base_image(path) != IMG_STATUS_OK) {
        return false;
    }
    if (!read_layout(path, layout)) {
        return false;
    }
    if ((layout->blocks_in_image < 4U) || (layout->span == 0U)) {
        return false;
    }
    block_map[0] = 1U;
    block_map[1] = free_entry;
    block_map[2] = free_entry;
    block_map[3] = free_entry;
    for (std::uint32_t index = 0U; index < 4U; ++index) {
        store_u32(raw + (static_cast<std::size_t>(index) * 4U), block_map[index]);
    }
    if (!patch_u32(path, kBlocksAllocatedField, 1U)) {
        return false;
    }
    if (!patch_bytes(path, layout->offset_bmap, raw, sizeof(raw))) {
        return false;
    }
    layout->blocks_allocated = 1U;
    return true;
}

bool prepare_duplicate_block_map_image(const std::string& path, ImageLayout* layout)
{
    const std::uint32_t free_entry = VDI_BLOCK_FREE;
    std::uint32_t block_map[4];
    unsigned char raw[16];
    std::vector<std::uint8_t> zeros;

    if (create_base_image(path) != IMG_STATUS_OK) {
        return false;
    }
    if (!read_layout(path, layout)) {
        return false;
    }
    if ((layout->blocks_in_image < 4U) || (layout->span == 0U)) {
        return false;
    }
    block_map[0] = 0U;
    block_map[1] = 0U;
    block_map[2] = free_entry;
    block_map[3] = free_entry;
    for (std::uint32_t index = 0U; index < 4U; ++index) {
        store_u32(raw + (static_cast<std::size_t>(index) * 4U), block_map[index]);
    }
    if (!patch_u32(path, kBlocksAllocatedField, 2U)) {
        return false;
    }
    if (!patch_bytes(path, layout->offset_bmap, raw, sizeof(raw))) {
        return false;
    }
    zeros.assign(static_cast<std::size_t>(layout->span), 0U);
    if (!patch_bytes(
            path,
            static_cast<std::uint64_t>(layout->offset_data) +
                static_cast<std::uint64_t>(layout->span),
            zeros.data(),
            zeros.size())) {
        return false;
    }
    layout->blocks_allocated = 2U;
    return true;
}

struct JournalInfo {
    std::uint64_t start{0};
    std::uint64_t length{0};
};

bool begin_journal(const std::string& path, JournalInfo* info)
{
    img_instance io{};
    vdi_file_context* context = nullptr;
    vdi_transaction_plan plan{};
    std::uint32_t* reverse_block_map = nullptr;
    bool ok = true;

    if (info == nullptr) {
        return false;
    }
    if (open_existing(path, &io) != IMG_STATUS_OK) {
        return false;
    }
    if (vdi_get_context(&io, &context) != IMG_STATUS_OK) {
        img_instance_close(&io);
        return false;
    }
    reverse_block_map = static_cast<std::uint32_t*>(std::calloc(
        static_cast<std::size_t>(context->header.blocks_in_image),
        sizeof(std::uint32_t)));
    if (reverse_block_map == nullptr) {
        img_instance_close(&io);
        return false;
    }

    ok = vdi_build_reverse_block_map(context, reverse_block_map) == IMG_STATUS_OK;
    if (ok) {
        ok = vdi_plan_init(context, &plan) == IMG_STATUS_OK;
    }
    if (ok) {
        ok = vdi_plan_pack_allocated_entries(
                 context,
                 &plan,
                 reverse_block_map) == IMG_STATUS_OK;
    }
    if (ok) {
        ok = plan.move_count > 0U;
    }
    if (ok) {
        ok = vdi_transaction_begin(context, &plan) == IMG_STATUS_OK;
    }
    if (ok) {
        info->start = plan.journal_start;
        info->length = plan.journal_length;
    }

    vdi_plan_free(&plan);
    std::free(reverse_block_map);
    img_instance_close(&io);
    return ok;
}

bool open_image(const std::string& path, vdi_file_info* info)
{
    img_instance io{};
    img_status status;

    status = open_existing(path, &io);
    if (status != IMG_STATUS_OK) {
        std::cout << "  open failed: " << img_status_string(status) << '\n';
        return false;
    }
    if (info != nullptr) {
        status = vdi_file_get_info(&io, info);
    }
    img_instance_close(&io);
    return status == IMG_STATUS_OK;
}

bool read_logical_block(const std::string& path, std::uint32_t block_index, std::vector<std::uint8_t>* data)
{
    img_instance io{};
    img_status status;

    if (data == nullptr) {
        return false;
    }
    status = open_existing(path, &io);
    if (status != IMG_STATUS_OK) {
        return false;
    }
    data->assign(kBlockSize, 0U);
    {
        byteio_status io_status = byteio_read_at(&io.io,
            static_cast<std::uint64_t>(block_index) * kBlockSize,
            data->data(),
            data->size());
        img_instance_close(&io);
        return io_status == BYTEIO_STATUS_OK;
    }
}

bool block_is_filled(const std::vector<std::uint8_t>& data, std::uint8_t value)
{
    for (std::uint8_t byte : data) {
        if (byte != value) {
            return false;
        }
    }
    return true;
}

void test_hole_image_opens_without_truncation()
{
    TempFile image("journal-hole", ".vdi");
    ImageLayout layout{};

    check(prepare_hole_image(image.text(), &layout), "hole image is prepared");
    const std::uint64_t size_before = file_size_of(image.text());
    check(
        size_before ==
            static_cast<std::uint64_t>(layout.offset_data) +
                (2ULL * static_cast<std::uint64_t>(layout.span)),
        "hole image host size equals the block-map extent");

    vdi_file_info info{};
    check(open_image(image.text(), &info), "hole image opens");
    check(info.blocks_allocated == 1U, "hole image keeps blocks_allocated");
    check(info.host_size_bytes == size_before, "hole image is not truncated on open");

    unsigned char raw_map[16] = {0};
    check(read_bytes_at(image.text(), layout.offset_bmap, raw_map, sizeof(raw_map)), "hole image block map is readable");
    check(
        (vdi_read_le32(raw_map + 0U) == 1U) &&
            (vdi_read_le32(raw_map + 4U) == VDI_BLOCK_FREE) &&
            (vdi_read_le32(raw_map + 8U) == VDI_BLOCK_FREE) &&
            (vdi_read_le32(raw_map + 12U) == VDI_BLOCK_FREE),
        "hole image block map is unchanged");
}

void test_uncommitted_extension_is_truncated_to_block_map_end()
{
    TempFile image("journal-zero-tail", ".vdi");
    ImageLayout layout{};

    check(prepare_hole_image(image.text(), &layout), "zero-tail image is prepared");
    const std::uint64_t size_before = file_size_of(image.text());
    check(append_zero_tail(image.text(), size_before, 4096U), "zero-tail extension is written");

    vdi_file_info info{};
    img_instance io{};
    {
        img_instance rejected_io{};
        img_open_result result{};

        check(
            open_existing_result(
                image.text(),
                IMG_OPEN_FLAG_OPEN_EXISTING,
                &result,
                &rejected_io) == IMG_STATUS_LAYOUT_ERROR &&
                result.image_state == IMG_IMAGE_STATE_REPAIRABLE,
            "uncommitted extension reports repairable without SAFE_REPAIR");
        check(file_size_of(image.text()) == size_before + 4096U,
            "uncommitted extension is not truncated without SAFE_REPAIR");
        check(rejected_io.context == nullptr, "repairable open leaves no usable handle");
    }
    {
        img_instance ro_io{};
        img_open_result result{};

        check(
            open_existing_result(
                image.text(),
                IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY |
                    IMG_OPEN_FLAG_SAFE_REPAIR,
                &result,
                &ro_io) == IMG_STATUS_UNSUPPORTED &&
                result.image_state == IMG_IMAGE_STATE_REPAIRABLE,
            "read-only SAFE_REPAIR reports repairable extension");
        check(file_size_of(image.text()) == size_before + 4096U,
            "read-only SAFE_REPAIR leaves extension unchanged");
    }
    check(
        open_vdi_io(
            image.text(),
            IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
            0U,
            &io) == IMG_STATUS_OK,
        "uncommitted extension image opens with SAFE_REPAIR");
    check(vdi_file_get_info(&io, &info) == IMG_STATUS_OK &&
              info.host_size_bytes == size_before,
        "uncommitted extension is truncated to the block-map end");
    img_instance_close(&io);

    unsigned char raw_map[16] = {0};
    check(read_bytes_at(image.text(), layout.offset_bmap, raw_map, sizeof(raw_map)), "zero-tail block map is readable");
    check(
        (vdi_read_le32(raw_map + 0U) == 1U) &&
            (vdi_read_le32(raw_map + 4U) == VDI_BLOCK_FREE),
        "zero-tail truncation keeps the block map");
}

void test_nonzero_uncommitted_block_tail_is_truncated()
{
    TempFile image("journal-nonzero-tail", ".vdi");
    ImageLayout layout{};

    check(prepare_hole_image(image.text(), &layout), "nonzero-tail image is prepared");
    const std::uint64_t size_before = file_size_of(image.text());
    std::vector<std::uint8_t> block(static_cast<std::size_t>(layout.span));
    for (std::size_t i = 0U; i < block.size(); ++i) {
        block[i] = static_cast<std::uint8_t>((i * 37U + 11U) & 0xffU);
    }
    check(
        write_file_at(image.text(), size_before, block.data(), block.size()),
        "nonzero uncommitted block span is appended");

    {
        img_instance io{};
        img_open_result result{};

        check(
            open_existing_result(image.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &result, &io) ==
                    IMG_STATUS_LAYOUT_ERROR &&
                result.image_state == IMG_IMAGE_STATE_REPAIRABLE &&
                file_size_of(image.text()) == size_before + block.size(),
            "nonzero uncommitted tail reports repairable and stays unchanged");
    }
    vdi_file_info info{};
    img_instance io{};
    check(
        open_vdi_io(
            image.text(),
            IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
            0U,
            &io) == IMG_STATUS_OK &&
            vdi_file_get_info(&io, &info) == IMG_STATUS_OK,
        "nonzero uncommitted block tail image opens with SAFE_REPAIR");
    check(info.host_size_bytes == size_before, "nonzero uncommitted block tail is truncated to the block-map end");
    check(file_size_of(image.text()) == size_before, "host file shrinks back to data end");
    img_instance_close(&io);

    unsigned char raw_map[16] = {0};
    check(read_bytes_at(image.text(), layout.offset_bmap, raw_map, sizeof(raw_map)), "nonzero-tail block map is readable");
    check(
        (vdi_read_le32(raw_map + 0U) == 1U) &&
            (vdi_read_le32(raw_map + 4U) == VDI_BLOCK_FREE),
        "nonzero-tail truncation keeps the committed block map");
}

void test_non_span_uncommitted_tail_is_rejected()
{
    TempFile image("journal-unaligned-tail", ".vdi");
    ImageLayout layout{};

    check(prepare_hole_image(image.text(), &layout), "unaligned-tail image is prepared");
    const std::uint64_t size_before = file_size_of(image.text());
    std::vector<std::uint8_t> garbage(1234U, 0x5cU);
    check(
        write_file_at(image.text(), size_before, garbage.data(), garbage.size()),
        "unaligned nonzero tail is appended");

    {
        img_instance io{};
        img_open_result result{};

        check(
            open_existing_result(image.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &result, &io) ==
                    IMG_STATUS_LAYOUT_ERROR &&
                result.image_state == IMG_IMAGE_STATE_UNREPAIRABLE,
            "unaligned nonzero tail is rejected as unrepatriable");
        check(
            open_existing_result(
                image.text(),
                IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                &result,
                &io) == IMG_STATUS_LAYOUT_ERROR &&
                result.image_state == IMG_IMAGE_STATE_UNREPAIRABLE,
            "unaligned nonzero tail is unrepatriable with SAFE_REPAIR");
    }
    check(file_size_of(image.text()) == size_before + garbage.size(), "rejected unaligned tail leaves file size unchanged");
}

void test_valid_journal_rolls_forward()
{
    TempFile image("journal-roll-forward", ".vdi");
    ImageLayout layout{};
    JournalInfo journal{};

    check(prepare_hole_image(image.text(), &layout), "roll-forward image is prepared");
    const std::uint64_t size_before = file_size_of(image.text());
    check(begin_journal(image.text(), &journal), "valid journal is written");
    check(journal.start == size_before, "valid journal starts at the old host end");

    const std::uint64_t journal_file_size = file_size_of(image.text());
    {
        img_instance io{};
        img_open_result result{};

        check(
            open_existing_result(image.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &result, &io) ==
                    IMG_STATUS_LAYOUT_ERROR &&
                result.image_state == IMG_IMAGE_STATE_REPAIRABLE,
            "valid journal reports repairable without SAFE_REPAIR");
        check(file_size_of(image.text()) == journal_file_size,
            "valid journal is not replayed without SAFE_REPAIR");
        check(io.context == nullptr, "repairable journal open leaves no handle");
    }
    {
        img_instance io{};
        img_open_result result{};

        check(
            open_existing_result(
                image.text(),
                IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY |
                    IMG_OPEN_FLAG_SAFE_REPAIR,
                &result,
                &io) == IMG_STATUS_UNSUPPORTED &&
                result.image_state == IMG_IMAGE_STATE_REPAIRABLE,
            "read-only SAFE_REPAIR reports repairable journal");
        check(file_size_of(image.text()) == journal_file_size,
            "read-only SAFE_REPAIR leaves journal image unchanged");
    }
    vdi_file_info info{};
    img_instance io{};
    check(
        open_vdi_io(
            image.text(),
            IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
            0U,
            &io) == IMG_STATUS_OK &&
            vdi_file_get_info(&io, &info) == IMG_STATUS_OK,
        "valid journal image opens with SAFE_REPAIR");
    check(info.blocks_allocated == 1U, "valid journal rolls forward the allocation count");
    check(
        info.host_size_bytes ==
            static_cast<std::uint64_t>(layout.offset_data) +
                static_cast<std::uint64_t>(layout.span),
        "valid journal clears the tail and shrinks to the target size");
    img_instance_close(&io);

    unsigned char raw_map[16] = {0};
    check(read_bytes_at(image.text(), layout.offset_bmap, raw_map, sizeof(raw_map)), "rolled-forward block map is readable");
    check(
        (vdi_read_le32(raw_map + 0U) == 0U) &&
            (vdi_read_le32(raw_map + 4U) == VDI_BLOCK_FREE),
        "valid journal publishes the packed block map");

    std::vector<std::uint8_t> block;
    check(read_logical_block(image.text(), 0U, &block), "rolled-forward block is readable");
    check(block_is_filled(block, 0xb2U), "valid journal replays the staged block");
}

void test_half_written_start_marker_rolls_back()
{
    TempFile image("journal-start-partial", ".vdi");
    ImageLayout layout{};
    JournalInfo journal{};

    check(prepare_hole_image(image.text(), &layout), "start-marker-partial image is prepared");
    check(begin_journal(image.text(), &journal), "start-marker journal is written");
    check(
        patch_u32(
            image.text(),
            journal.start + journal.length +
                VDI_JOURNAL_MARKER_SIZE +
                VDI_JOURNAL_MARKER_OFFSET_VERSION,
            0U),
        "start marker version is zeroed");

    {
        img_instance io{};
        img_open_result result{};

        check(
            open_existing_result(image.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &result, &io) ==
                    IMG_STATUS_LAYOUT_ERROR &&
                result.image_state == IMG_IMAGE_STATE_REPAIRABLE,
            "half-written start marker reports repairable");
    }
    vdi_file_info info{};
    img_instance io{};
    check(
        open_vdi_io(
            image.text(),
            IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
            0U,
            &io) == IMG_STATUS_OK &&
            vdi_file_get_info(&io, &info) == IMG_STATUS_OK,
        "half-written start marker image opens with SAFE_REPAIR");
    check(info.blocks_allocated == 1U, "half-written start marker keeps the allocation count");
    check(info.host_size_bytes == journal.start, "half-written start marker truncates the extension");
    img_instance_close(&io);

    unsigned char raw_map[16] = {0};
    check(read_bytes_at(image.text(), layout.offset_bmap, raw_map, sizeof(raw_map)), "start-marker-partial block map is readable");
    check(
        (vdi_read_le32(raw_map + 0U) == 1U) &&
            (vdi_read_le32(raw_map + 4U) == VDI_BLOCK_FREE),
        "half-written start marker keeps the block map");
}

void test_half_written_apply_marker_rolls_back_without_replay()
{
    TempFile image("journal-apply-partial", ".vdi");
    ImageLayout layout{};
    JournalInfo journal{};

    check(prepare_hole_image(image.text(), &layout), "apply-marker-partial image is prepared");
    check(begin_journal(image.text(), &journal), "apply-marker journal is written");
    check(
        patch_u32(
            image.text(),
            journal.start + journal.length + VDI_JOURNAL_MARKER_OFFSET_CRC32,
            0U),
        "apply marker CRC is zeroed");

    {
        img_instance io{};
        img_open_result result{};

        check(
            open_existing_result(image.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &result, &io) ==
                    IMG_STATUS_LAYOUT_ERROR &&
                result.image_state == IMG_IMAGE_STATE_REPAIRABLE,
            "half-written apply marker reports repairable");
    }
    vdi_file_info info{};
    img_instance io{};
    check(
        open_vdi_io(
            image.text(),
            IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
            0U,
            &io) == IMG_STATUS_OK &&
            vdi_file_get_info(&io, &info) == IMG_STATUS_OK,
        "half-written apply marker image opens with SAFE_REPAIR");
    check(info.blocks_allocated == 1U, "half-written apply marker keeps the allocation count");
    check(info.host_size_bytes == journal.start, "half-written apply marker truncates back to journal_start");
    img_instance_close(&io);

    unsigned char raw_map[16] = {0};
    check(read_bytes_at(image.text(), layout.offset_bmap, raw_map, sizeof(raw_map)), "apply-marker-partial block map is readable");
    check(
        (vdi_read_le32(raw_map + 0U) == 1U) &&
            (vdi_read_le32(raw_map + 4U) == VDI_BLOCK_FREE),
        "half-written apply marker does not replay the target map");

    std::vector<std::uint8_t> block;
    check(read_logical_block(image.text(), 0U, &block), "apply-marker-partial source block is readable");
    check(block_is_filled(block, 0xb2U), "half-written apply marker preserves the data region");
}

void test_corrupt_journal_record_is_rejected_untouched()
{
    TempFile image("journal-crc-corrupt", ".vdi");
    ImageLayout layout{};
    JournalInfo journal{};

    check(prepare_hole_image(image.text(), &layout), "crc-corrupt image is prepared");
    check(begin_journal(image.text(), &journal), "crc-corrupt journal is written");
    const std::uint64_t size_before = file_size_of(image.text());

    unsigned char map_before[16] = {0};
    check(read_bytes_at(image.text(), layout.offset_bmap, map_before, sizeof(map_before)), "crc-corrupt block map is readable before open");

    unsigned char corrupted = 0U;
    check(
        read_bytes_at(
            image.text(),
            journal.start + VDI_JOURNAL_HEADER_SIZE,
            &corrupted,
            sizeof(corrupted)),
        "journal payload byte is readable");
    corrupted ^= 0xa5U;
    check(
        patch_bytes(
            image.text(),
            journal.start + VDI_JOURNAL_HEADER_SIZE,
            &corrupted,
            sizeof(corrupted)),
        "journal payload byte is corrupted");

    {
        img_instance io{};
        img_open_result result{};

        check(
            open_existing_result(image.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &result, &io) ==
                    IMG_STATUS_LAYOUT_ERROR &&
                result.image_state == IMG_IMAGE_STATE_UNREPAIRABLE,
            "complete journal with a bad CRC is rejected as unrepatriable");
        check(
            open_existing_result(
                image.text(),
                IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                &result,
                &io) == IMG_STATUS_LAYOUT_ERROR &&
                result.image_state == IMG_IMAGE_STATE_UNREPAIRABLE,
            "bad CRC journal remains unrepatriable with SAFE_REPAIR");
    }
    check(file_size_of(image.text()) == size_before, "rejected journal is not truncated");

    unsigned char map_after[16] = {0};
    check(read_bytes_at(image.text(), layout.offset_bmap, map_after, sizeof(map_after)), "crc-corrupt block map is readable after open");
    check(std::memcmp(map_before, map_after, sizeof(map_before)) == 0, "rejected journal leaves the block map untouched");
}

void test_start_marker_first_byte_only_is_uncommitted_extension()
{
    TempFile image("journal-start-prefix", ".vdi");
    ImageLayout layout{};

    check(prepare_hole_image(image.text(), &layout), "start-marker-prefix image is prepared");
    const std::uint64_t size_before = file_size_of(image.text());
    const std::uint64_t extension = 2048U;
    check(append_zero_tail(image.text(), size_before, extension), "start-marker-prefix extension is written");
    check(
        write_marker_slot(
            image.text(),
            size_before + extension - static_cast<std::uint64_t>(VDI_JOURNAL_MARKER_SIZE),
            static_cast<unsigned char>('Y')),
        "start marker slot holds only the first magic byte");

    {
        img_instance io{};
        img_open_result result{};

        check(
            open_existing_result(image.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &result, &io) ==
                    IMG_STATUS_LAYOUT_ERROR &&
                result.image_state == IMG_IMAGE_STATE_REPAIRABLE,
            "first-byte start marker reports repairable");
    }
    vdi_file_info info{};
    img_instance io{};
    check(
        open_vdi_io(
            image.text(),
            IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
            0U,
            &io) == IMG_STATUS_OK &&
            vdi_file_get_info(&io, &info) == IMG_STATUS_OK,
        "first-byte start marker image opens with SAFE_REPAIR");
    check(info.blocks_allocated == 1U, "first-byte start marker keeps the allocation count");
    check(info.host_size_bytes == size_before, "first-byte start marker truncates to the block-map end");
    img_instance_close(&io);

    unsigned char raw_map[16] = {0};
    check(read_bytes_at(image.text(), layout.offset_bmap, raw_map, sizeof(raw_map)), "first-byte start-marker block map is readable");
    check(
        (vdi_read_le32(raw_map + 0U) == 1U) &&
            (vdi_read_le32(raw_map + 4U) == VDI_BLOCK_FREE),
        "first-byte start marker keeps the block map");
}

void test_apply_marker_first_byte_only_does_not_replay()
{
    TempFile image("journal-apply-prefix", ".vdi");
    ImageLayout layout{};
    JournalInfo journal{};

    check(prepare_hole_image(image.text(), &layout), "apply-marker-prefix image is prepared");
    check(begin_journal(image.text(), &journal), "apply-marker-prefix journal is written");
    check(
        write_marker_slot(
            image.text(),
            journal.start + journal.length,
            static_cast<unsigned char>('Y')),
        "apply marker slot holds only the first magic byte");

    {
        img_instance io{};
        img_open_result result{};

        check(
            open_existing_result(image.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &result, &io) ==
                    IMG_STATUS_LAYOUT_ERROR &&
                result.image_state == IMG_IMAGE_STATE_REPAIRABLE,
            "first-byte apply marker reports repairable");
    }
    vdi_file_info info{};
    img_instance io{};
    check(
        open_vdi_io(
            image.text(),
            IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
            0U,
            &io) == IMG_STATUS_OK &&
            vdi_file_get_info(&io, &info) == IMG_STATUS_OK,
        "first-byte apply marker image opens with SAFE_REPAIR");
    check(info.blocks_allocated == 1U, "first-byte apply marker keeps the allocation count");
    check(info.host_size_bytes == journal.start, "first-byte apply marker truncates back to journal_start");
    img_instance_close(&io);

    unsigned char raw_map[16] = {0};
    check(read_bytes_at(image.text(), layout.offset_bmap, raw_map, sizeof(raw_map)), "first-byte apply-marker block map is readable");
    check(
        (vdi_read_le32(raw_map + 0U) == 1U) &&
            (vdi_read_le32(raw_map + 4U) == VDI_BLOCK_FREE),
        "first-byte apply marker does not replay the target map");

    std::vector<std::uint8_t> block;
    check(read_logical_block(image.text(), 0U, &block), "first-byte apply-marker source block is readable");
    check(block_is_filled(block, 0xb2U), "first-byte apply marker preserves the data region");
}

void test_non_prefix_garbage_in_start_marker_slot_is_rejected()
{
    TempFile image("journal-start-garbage", ".vdi");
    ImageLayout layout{};
    JournalInfo journal{};

    check(prepare_hole_image(image.text(), &layout), "start-marker-garbage image is prepared");
    check(begin_journal(image.text(), &journal), "start-marker-garbage journal is written");
    const std::uint64_t size_before = file_size_of(image.text());
    check(
        write_marker_slot(
            image.text(),
            journal.start + journal.length +
                static_cast<std::uint64_t>(VDI_JOURNAL_MARKER_SIZE),
            static_cast<unsigned char>('X')),
        "start marker slot is overwritten with non-prefix garbage");

    {
        img_instance io{};
        img_open_result result{};

        check(
            open_existing_result(
                image.text(),
                IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                &result,
                &io) == IMG_STATUS_LAYOUT_ERROR &&
                result.image_state == IMG_IMAGE_STATE_UNREPAIRABLE,
            "non-prefix garbage in the start marker slot is rejected as unrepatriable");
    }
    check(file_size_of(image.text()) == size_before, "rejected non-prefix garbage leaves the file size unchanged");
}

void test_duplicate_block_map_is_rejected_without_truncation()
{
    TempFile image("journal-duplicate-map", ".vdi");
    ImageLayout layout{};

    check(prepare_duplicate_block_map_image(image.text(), &layout), "duplicate-map image is prepared");
    const std::uint64_t size_before = file_size_of(image.text());
    check(
        size_before ==
            static_cast<std::uint64_t>(layout.offset_data) +
                (2ULL * static_cast<std::uint64_t>(layout.span)),
        "duplicate-map host size covers two block spans");

    {
        img_instance io{};
        img_open_result result{};

        check(
            open_existing_result(
                image.text(),
                IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                &result,
                &io) == IMG_STATUS_LAYOUT_ERROR &&
                result.image_state == IMG_IMAGE_STATE_UNREPAIRABLE,
            "duplicate block map is rejected as unrepatriable");
    }
    check(file_size_of(image.text()) == size_before, "rejected duplicate block map is not truncated");
}

} // namespace

void run_journal_tests()
{
    test_hole_image_opens_without_truncation();
    test_uncommitted_extension_is_truncated_to_block_map_end();
    test_nonzero_uncommitted_block_tail_is_truncated();
    test_non_span_uncommitted_tail_is_rejected();
    test_valid_journal_rolls_forward();
    test_half_written_start_marker_rolls_back();
    test_half_written_apply_marker_rolls_back_without_replay();
    test_corrupt_journal_record_is_rejected_untouched();
    test_start_marker_first_byte_only_is_uncommitted_extension();
    test_apply_marker_first_byte_only_does_not_replay();
    test_non_prefix_garbage_in_start_marker_slot_is_rejected();
    test_duplicate_block_map_is_rejected_without_truncation();
}
