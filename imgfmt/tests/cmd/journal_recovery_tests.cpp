/*
 * Journal recovery regression tests.
 *
 * These cases reuse the interactive test host (TestSession) and the stdio
 * img_io stub from this directory; only the image bytes are prepared by hand
 * so each crash window can be reproduced deterministically.  A journal that
 * is actually valid is produced by the production planner: the test opens the
 * image, plans a pack, calls imgfmt_vdi_transaction_begin() and closes before
 * applying, leaving the same on-disk journal a crash would leave.
 */

#include "session.h"
#include "io_stdio.h"

extern "C" {
#include "../../src/vdi/internal.h"
}

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace {

constexpr std::uint32_t kBlockSize = 1024U * 1024U;
constexpr std::uint64_t kDiskSize = 4ULL * kBlockSize;

constexpr std::uint64_t kHeaderFileOffset = IMGFMT_VDI_PRE_HEADER_SIZE;
constexpr std::uint64_t kOffsetBmapField =
    kHeaderFileOffset + IMGFMT_VDI_HEADER_OFFSET_OFFSET_BMAP;
constexpr std::uint64_t kOffsetDataField =
    kHeaderFileOffset + IMGFMT_VDI_HEADER_OFFSET_OFFSET_DATA;
constexpr std::uint64_t kBlockSizeField =
    kHeaderFileOffset + IMGFMT_VDI_HEADER_OFFSET_BLOCK_SIZE;
constexpr std::uint64_t kBlockExtraField =
    kHeaderFileOffset + IMGFMT_VDI_HEADER_OFFSET_BLOCK_EXTRA;
constexpr std::uint64_t kBlocksInImageField =
    kHeaderFileOffset + IMGFMT_VDI_HEADER_OFFSET_BLOCKS_IN_IMAGE;
constexpr std::uint64_t kBlocksAllocatedField =
    kHeaderFileOffset + IMGFMT_VDI_HEADER_OFFSET_BLOCKS_ALLOCATED;

int failures = 0;
std::uint64_t temp_counter = 0U;

void check(bool condition, const std::string& what)
{
    if (condition) {
        std::cout << "PASS: " << what << '\n';
    } else {
        failures += 1;
        std::cout << "FAIL: " << what << '\n';
    }
}

class TempImage {
public:
    explicit TempImage(const std::string& name)
    {
        std::error_code error;
        const std::filesystem::path directory =
            std::filesystem::temp_directory_path(error);
        const std::string file_name =
            "imgfmt-journal-" + name + "-" +
            std::to_string(++temp_counter) + "-" +
            std::to_string(
                std::chrono::steady_clock::now().time_since_epoch().count()) +
            ".vdi";
        path_ = (error ? std::filesystem::path(".") : directory) / file_name;
    }

    ~TempImage()
    {
        std::error_code error;
        std::filesystem::remove(path_, error);
    }

    TempImage(const TempImage&) = delete;
    TempImage& operator=(const TempImage&) = delete;

    std::string text() const
    {
        return path_.string();
    }

private:
    std::filesystem::path path_;
};

struct RawFile {
    img_io io{};
    bool opened{false};

    ~RawFile()
    {
        if (opened) {
            img_io_close(&io);
        }
    }

    bool open(const std::string& path)
    {
        opened = imgfmt_test_stdio_open(path.c_str(), &io) == IMG_STATUS_OK;
        return opened;
    }
};

struct ImageLayout {
    std::uint32_t offset_bmap{0};
    std::uint32_t offset_data{0};
    std::uint32_t block_size{0};
    std::uint32_t block_extra{0};
    std::uint32_t blocks_in_image{0};
    std::uint32_t blocks_allocated{0};
    std::uint32_t span{0};
};

std::uint32_t read_u32(img_io* io, std::uint64_t offset)
{
    unsigned char raw[4] = {0U, 0U, 0U, 0U};

    if (img_io_read_at(io, offset, raw, sizeof(raw)) != IMG_STATUS_OK) {
        return 0U;
    }
    return imgfmt_vdi_read_le32(raw);
}

void store_u32(unsigned char* raw, std::uint32_t value)
{
    raw[0] = static_cast<unsigned char>(value & 0xffU);
    raw[1] = static_cast<unsigned char>((value >> 8U) & 0xffU);
    raw[2] = static_cast<unsigned char>((value >> 16U) & 0xffU);
    raw[3] = static_cast<unsigned char>((value >> 24U) & 0xffU);
}

bool read_layout(const std::string& path, ImageLayout* layout)
{
    RawFile file;

    if ((layout == nullptr) || !file.open(path)) {
        return false;
    }
    layout->offset_bmap = read_u32(&file.io, kOffsetBmapField);
    layout->offset_data = read_u32(&file.io, kOffsetDataField);
    layout->block_size = read_u32(&file.io, kBlockSizeField);
    layout->block_extra = read_u32(&file.io, kBlockExtraField);
    layout->blocks_in_image = read_u32(&file.io, kBlocksInImageField);
    layout->blocks_allocated = read_u32(&file.io, kBlocksAllocatedField);
    layout->span = layout->block_size + layout->block_extra;
    return true;
}

std::uint64_t file_size(const std::string& path)
{
    std::error_code error;
    const std::uint64_t size = std::filesystem::file_size(path, error);
    return error ? 0U : size;
}

bool patch_bytes(const std::string& path, std::uint64_t offset, const void* data, std::size_t length)
{
    RawFile file;

    if (!file.open(path)) {
        return false;
    }
    if (img_io_write_at(&file.io, offset, data, length) != IMG_STATUS_OK) {
        return false;
    }
    return img_io_flush(&file.io) == IMG_STATUS_OK;
}

bool patch_u32(const std::string& path, std::uint64_t offset, std::uint32_t value)
{
    unsigned char raw[4];

    store_u32(raw, value);
    return patch_bytes(path, offset, raw, sizeof(raw));
}

/*
 * Overwrite one marker slot with a single leading byte followed by zeros.
 * 'Y' is the first byte of both marker magics, so this reproduces a 512 byte
 * marker write torn inside the magic; any other byte is foreign garbage.
 */
bool write_marker_slot(
    const std::string& path,
    std::uint64_t offset,
    unsigned char first_byte)
{
    std::vector<unsigned char> slot(IMGFMT_VDI_JOURNAL_MARKER_SIZE, 0U);

    slot[0] = first_byte;
    return patch_bytes(path, offset, slot.data(), slot.size());
}

bool read_bytes_at(const std::string& path, std::uint64_t offset, void* data, std::size_t length)
{
    RawFile file;

    if (!file.open(path)) {
        return false;
    }
    return img_io_read_at(&file.io, offset, data, length) == IMG_STATUS_OK;
}

img_status create_base_image(const std::string& path)
{
    TestSession session{};
    std::vector<std::uint8_t> first(kBlockSize, 0xa1U);
    std::vector<std::uint8_t> second(kBlockSize, 0xb2U);
    img_status status;

    status = imgfmt_test_open_with_create_size(
        &session,
        TestFormatKind::Vdi,
        path,
        true,
        kDiskSize,
        true,
        IMGFMT_VDI_IMAGE_TYPE_DYNAMIC,
        true,
        kBlockSize,
        false,
        0U);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = imgfmt_test_write(&session, 0U, first);
    if (status == IMG_STATUS_OK) {
        status = imgfmt_test_write(&session, kBlockSize, second);
    }
    {
        const img_status close_status = imgfmt_test_close(&session);
        if (status == IMG_STATUS_OK) {
            status = close_status;
        }
    }
    return status;
}

/*
 * Leave a valid block map with a hole: two allocated entries [0, 1] become
 * [FREE, 0] with blocks_allocated = 1.  The physical block at entry 1 holds
 * the second write, and the file still covers max_entry + 1 spans, so the
 * data region end is larger than blocks_allocated * span.
 */
bool prepare_hole_image(const std::string& path, ImageLayout* layout)
{
    const std::uint32_t free_entry = IMGFMT_VDI_BLOCK_FREE;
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

/*
 * Produce an image whose block map references physical entry 0 twice while
 * blocks_allocated claims two blocks, and whose second physical block is
 * zero.  The old recovery path computed the block-map extent without the
 * duplicate check and truncated the zero tail before layout validation saw
 * the conflict.
 */
bool prepare_duplicate_block_map_image(const std::string& path, ImageLayout* layout)
{
    const std::uint32_t free_entry = IMGFMT_VDI_BLOCK_FREE;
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
    TestSession session{};
    imgfmt_vdi_file_context* context = nullptr;
    imgfmt_vdi_transaction_plan plan{};
    std::uint32_t* reverse_block_map = nullptr;
    bool ok = true;

    if (info == nullptr) {
        return false;
    }
    if (imgfmt_test_open(&session, TestFormatKind::Vdi, path) != IMG_STATUS_OK) {
        return false;
    }
    if (imgfmt_vdi_get_context(&session.image_file, &context) != IMG_STATUS_OK) {
        imgfmt_test_close(&session);
        return false;
    }
    reverse_block_map = static_cast<std::uint32_t*>(std::calloc(
        static_cast<std::size_t>(context->header.blocks_in_image),
        sizeof(std::uint32_t)));
    if (reverse_block_map == nullptr) {
        imgfmt_test_close(&session);
        return false;
    }

    ok = imgfmt_vdi_build_reverse_block_map(context, reverse_block_map) == IMG_STATUS_OK;
    if (ok) {
        ok = imgfmt_vdi_plan_init(context, &plan) == IMG_STATUS_OK;
    }
    if (ok) {
        ok = imgfmt_vdi_plan_pack_allocated_entries(
                 context,
                 &plan,
                 reverse_block_map) == IMG_STATUS_OK;
    }
    if (ok) {
        ok = plan.move_count > 0U;
    }
    if (ok) {
        ok = imgfmt_vdi_transaction_begin(context, &plan) == IMG_STATUS_OK;
    }
    if (ok) {
        info->start = plan.journal_start;
        info->length = plan.journal_length;
    }

    imgfmt_vdi_plan_free(&plan);
    std::free(reverse_block_map);
    {
        const img_status close_status = imgfmt_test_close(&session);
        if (ok && (close_status != IMG_STATUS_OK)) {
            ok = false;
        }
    }
    return ok;
}

bool open_image(const std::string& path, imgfmt_vdi_file_info* info)
{
    TestSession session{};
    img_status status;

    status = imgfmt_test_open(&session, TestFormatKind::Vdi, path);
    if (status != IMG_STATUS_OK) {
        std::cout << "  open failed: " << imgfmt_test_status_string(status) << '\n';
        return false;
    }
    if (info != nullptr) {
        status = imgfmt_vdi_file_get_info(&session.image_file, info);
    }
    {
        const img_status close_status = imgfmt_test_close(&session);
        if (status == IMG_STATUS_OK) {
            status = close_status;
        }
    }
    return status == IMG_STATUS_OK;
}

img_status open_status(const std::string& path)
{
    TestSession session{};
    const img_status status = imgfmt_test_open(
        &session,
        TestFormatKind::Vdi,
        path);

    if (status == IMG_STATUS_OK) {
        imgfmt_test_close(&session);
    }
    return status;
}

bool read_logical_block(const std::string& path, std::uint32_t block_index, std::vector<std::uint8_t>* data)
{
    TestSession session{};
    img_status status;

    if (data == nullptr) {
        return false;
    }
    status = imgfmt_test_open(&session, TestFormatKind::Vdi, path);
    if (status != IMG_STATUS_OK) {
        return false;
    }
    status = imgfmt_test_read(
        &session,
        static_cast<std::uint64_t>(block_index) * kBlockSize,
        kBlockSize,
        data);
    {
        const img_status close_status = imgfmt_test_close(&session);
        if (status == IMG_STATUS_OK) {
            status = close_status;
        }
    }
    return status == IMG_STATUS_OK;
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
    TempImage image("hole");
    ImageLayout layout{};

    check(prepare_hole_image(image.text(), &layout), "hole image is prepared");
    const std::uint64_t size_before = file_size(image.text());
    check(
        size_before ==
            static_cast<std::uint64_t>(layout.offset_data) +
                (2ULL * static_cast<std::uint64_t>(layout.span)),
        "hole image host size equals the block-map extent");

    imgfmt_vdi_file_info info{};
    check(open_image(image.text(), &info), "hole image opens");
    check(info.blocks_allocated == 1U, "hole image keeps blocks_allocated");
    check(
        info.host_size_bytes == size_before,
        "hole image is not truncated on open");

    unsigned char raw_map[16] = {0};
    check(
        read_bytes_at(image.text(), layout.offset_bmap, raw_map, sizeof(raw_map)),
        "hole image block map is readable");
    check(
        (imgfmt_vdi_read_le32(raw_map + 0U) == 1U) &&
            (imgfmt_vdi_read_le32(raw_map + 4U) == IMGFMT_VDI_BLOCK_FREE) &&
            (imgfmt_vdi_read_le32(raw_map + 8U) == IMGFMT_VDI_BLOCK_FREE) &&
            (imgfmt_vdi_read_le32(raw_map + 12U) == IMGFMT_VDI_BLOCK_FREE),
        "hole image block map is unchanged");
}

void test_uncommitted_extension_is_truncated_to_block_map_end()
{
    TempImage image("zero-tail");
    ImageLayout layout{};

    check(prepare_hole_image(image.text(), &layout), "zero-tail image is prepared");
    const std::uint64_t size_before = file_size(image.text());
    const std::uint64_t extension = 4096U;

    {
        RawFile file;
        check(file.open(image.text()), "zero-tail image is opened for extension");
        check(
            img_io_resize(&file.io, size_before + extension) == IMG_STATUS_OK,
            "zero-tail extension is resized");
        check(
            img_io_fill_range(&file.io, size_before, extension, 0U) == IMG_STATUS_OK,
            "zero-tail extension is zero filled");
        check(img_io_flush(&file.io) == IMG_STATUS_OK, "zero-tail extension is flushed");
    }

    imgfmt_vdi_file_info info{};
    check(open_image(image.text(), &info), "uncommitted extension image opens");
    check(
        info.host_size_bytes == size_before,
        "uncommitted extension is truncated to the block-map end");

    unsigned char raw_map[16] = {0};
    check(
        read_bytes_at(image.text(), layout.offset_bmap, raw_map, sizeof(raw_map)),
        "zero-tail block map is readable");
    check(
        (imgfmt_vdi_read_le32(raw_map + 0U) == 1U) &&
            (imgfmt_vdi_read_le32(raw_map + 4U) == IMGFMT_VDI_BLOCK_FREE),
        "zero-tail truncation keeps the block map");
}

void test_valid_journal_rolls_forward()
{
    TempImage image("roll-forward");
    ImageLayout layout{};
    JournalInfo journal{};

    check(prepare_hole_image(image.text(), &layout), "roll-forward image is prepared");
    const std::uint64_t size_before = file_size(image.text());
    check(begin_journal(image.text(), &journal), "valid journal is written");
    check(journal.start == size_before, "valid journal starts at the old host end");

    imgfmt_vdi_file_info info{};
    check(open_image(image.text(), &info), "valid journal image opens");
    check(info.blocks_allocated == 1U, "valid journal rolls forward the allocation count");
    check(
        info.host_size_bytes ==
            static_cast<std::uint64_t>(layout.offset_data) +
                static_cast<std::uint64_t>(layout.span),
        "valid journal clears the tail and shrinks to the target size");

    unsigned char raw_map[16] = {0};
    check(
        read_bytes_at(image.text(), layout.offset_bmap, raw_map, sizeof(raw_map)),
        "rolled-forward block map is readable");
    check(
        (imgfmt_vdi_read_le32(raw_map + 0U) == 0U) &&
            (imgfmt_vdi_read_le32(raw_map + 4U) == IMGFMT_VDI_BLOCK_FREE),
        "valid journal publishes the packed block map");

    std::vector<std::uint8_t> block;
    check(read_logical_block(image.text(), 0U, &block), "rolled-forward block is readable");
    check(
        block_is_filled(block, 0xb2U),
        "valid journal replays the staged block");
}

void test_half_written_start_marker_rolls_back()
{
    TempImage image("start-marker-partial");
    ImageLayout layout{};
    JournalInfo journal{};

    check(
        prepare_hole_image(image.text(), &layout),
        "start-marker-partial image is prepared");
    check(begin_journal(image.text(), &journal), "start-marker journal is written");
    check(
        patch_u32(
            image.text(),
            journal.start + journal.length +
                IMGFMT_VDI_JOURNAL_MARKER_SIZE +
                IMGFMT_VDI_JOURNAL_MARKER_OFFSET_VERSION,
            0U),
        "start marker version is zeroed");

    imgfmt_vdi_file_info info{};
    check(open_image(image.text(), &info), "half-written start marker image opens");
    check(info.blocks_allocated == 1U, "half-written start marker keeps the allocation count");
    check(
        info.host_size_bytes == journal.start,
        "half-written start marker truncates the extension to the block-map end");

    unsigned char raw_map[16] = {0};
    check(
        read_bytes_at(image.text(), layout.offset_bmap, raw_map, sizeof(raw_map)),
        "start-marker-partial block map is readable");
    check(
        (imgfmt_vdi_read_le32(raw_map + 0U) == 1U) &&
            (imgfmt_vdi_read_le32(raw_map + 4U) == IMGFMT_VDI_BLOCK_FREE),
        "half-written start marker keeps the block map");
}

void test_half_written_apply_marker_rolls_back_without_replay()
{
    TempImage image("apply-marker-partial");
    ImageLayout layout{};
    JournalInfo journal{};

    check(
        prepare_hole_image(image.text(), &layout),
        "apply-marker-partial image is prepared");
    check(begin_journal(image.text(), &journal), "apply-marker journal is written");
    check(
        patch_u32(
            image.text(),
            journal.start + journal.length +
                IMGFMT_VDI_JOURNAL_MARKER_OFFSET_CRC32,
            0U),
        "apply marker CRC is zeroed");

    imgfmt_vdi_file_info info{};
    check(open_image(image.text(), &info), "half-written apply marker image opens");
    check(info.blocks_allocated == 1U, "half-written apply marker keeps the allocation count");
    check(
        info.host_size_bytes == journal.start,
        "half-written apply marker truncates back to journal_start");

    unsigned char raw_map[16] = {0};
    check(
        read_bytes_at(image.text(), layout.offset_bmap, raw_map, sizeof(raw_map)),
        "apply-marker-partial block map is readable");
    check(
        (imgfmt_vdi_read_le32(raw_map + 0U) == 1U) &&
            (imgfmt_vdi_read_le32(raw_map + 4U) == IMGFMT_VDI_BLOCK_FREE),
        "half-written apply marker does not replay the target map");

    std::vector<std::uint8_t> block;
    check(
        read_logical_block(image.text(), 0U, &block),
        "apply-marker-partial source block is readable");
    check(
        block_is_filled(block, 0xb2U),
        "half-written apply marker preserves the data region");
}

void test_corrupt_journal_record_is_rejected_untouched()
{
    TempImage image("crc-corrupt");
    ImageLayout layout{};
    JournalInfo journal{};

    check(prepare_hole_image(image.text(), &layout), "crc-corrupt image is prepared");
    check(begin_journal(image.text(), &journal), "crc-corrupt journal is written");
    const std::uint64_t size_before = file_size(image.text());

    unsigned char map_before[16] = {0};
    check(
        read_bytes_at(image.text(), layout.offset_bmap, map_before, sizeof(map_before)),
        "crc-corrupt block map is readable before open");

    unsigned char corrupted = 0U;
    check(
        read_bytes_at(
            image.text(),
            journal.start + IMGFMT_VDI_JOURNAL_HEADER_SIZE,
            &corrupted,
            sizeof(corrupted)),
        "journal payload byte is readable");
    corrupted ^= 0xa5U;
    check(
        patch_bytes(
            image.text(),
            journal.start + IMGFMT_VDI_JOURNAL_HEADER_SIZE,
            &corrupted,
            sizeof(corrupted)),
        "journal payload byte is corrupted");

    check(
        open_status(image.text()) == IMG_STATUS_LAYOUT_ERROR,
        "complete journal with a bad CRC is rejected");
    check(
        file_size(image.text()) == size_before,
        "rejected journal is not truncated");

    unsigned char map_after[16] = {0};
    check(
        read_bytes_at(image.text(), layout.offset_bmap, map_after, sizeof(map_after)),
        "crc-corrupt block map is readable after open");
    check(
        std::memcmp(map_before, map_after, sizeof(map_before)) == 0,
        "rejected journal leaves the block map untouched");
}

void test_start_marker_first_byte_only_is_uncommitted_extension()
{
    TempImage image("start-marker-prefix");
    ImageLayout layout{};

    check(
        prepare_hole_image(image.text(), &layout),
        "start-marker-prefix image is prepared");
    const std::uint64_t size_before = file_size(image.text());
    const std::uint64_t extension = 2048U;
    {
        RawFile file;
        check(
            file.open(image.text()),
            "start-marker-prefix image is opened for extension");
        check(
            img_io_resize(&file.io, size_before + extension) == IMG_STATUS_OK,
            "start-marker-prefix extension is resized");
        check(
            img_io_fill_range(&file.io, size_before, extension, 0U) ==
                IMG_STATUS_OK,
            "start-marker-prefix extension is zero filled");
        check(
            img_io_flush(&file.io) == IMG_STATUS_OK,
            "start-marker-prefix extension is flushed");
    }
    check(
        write_marker_slot(
            image.text(),
            size_before + extension -
                static_cast<std::uint64_t>(IMGFMT_VDI_JOURNAL_MARKER_SIZE),
            static_cast<unsigned char>('Y')),
        "start marker slot holds only the first magic byte");

    imgfmt_vdi_file_info info{};
    check(
        open_image(image.text(), &info),
        "first-byte start marker image opens");
    check(
        info.blocks_allocated == 1U,
        "first-byte start marker keeps the allocation count");
    check(
        info.host_size_bytes == size_before,
        "first-byte start marker truncates to the block-map end");

    unsigned char raw_map[16] = {0};
    check(
        read_bytes_at(image.text(), layout.offset_bmap, raw_map, sizeof(raw_map)),
        "first-byte start-marker block map is readable");
    check(
        (imgfmt_vdi_read_le32(raw_map + 0U) == 1U) &&
            (imgfmt_vdi_read_le32(raw_map + 4U) == IMGFMT_VDI_BLOCK_FREE),
        "first-byte start marker keeps the block map");
}

void test_apply_marker_first_byte_only_does_not_replay()
{
    TempImage image("apply-marker-prefix");
    ImageLayout layout{};
    JournalInfo journal{};

    check(
        prepare_hole_image(image.text(), &layout),
        "apply-marker-prefix image is prepared");
    check(
        begin_journal(image.text(), &journal),
        "apply-marker-prefix journal is written");
    check(
        write_marker_slot(
            image.text(),
            journal.start + journal.length,
            static_cast<unsigned char>('Y')),
        "apply marker slot holds only the first magic byte");

    imgfmt_vdi_file_info info{};
    check(
        open_image(image.text(), &info),
        "first-byte apply marker image opens");
    check(
        info.blocks_allocated == 1U,
        "first-byte apply marker keeps the allocation count");
    check(
        info.host_size_bytes == journal.start,
        "first-byte apply marker truncates back to journal_start");

    unsigned char raw_map[16] = {0};
    check(
        read_bytes_at(image.text(), layout.offset_bmap, raw_map, sizeof(raw_map)),
        "first-byte apply-marker block map is readable");
    check(
        (imgfmt_vdi_read_le32(raw_map + 0U) == 1U) &&
            (imgfmt_vdi_read_le32(raw_map + 4U) == IMGFMT_VDI_BLOCK_FREE),
        "first-byte apply marker does not replay the target map");

    std::vector<std::uint8_t> block;
    check(
        read_logical_block(image.text(), 0U, &block),
        "first-byte apply-marker source block is readable");
    check(
        block_is_filled(block, 0xb2U),
        "first-byte apply marker preserves the data region");
}

void test_non_prefix_garbage_in_start_marker_slot_is_rejected()
{
    TempImage image("start-marker-garbage");
    ImageLayout layout{};
    JournalInfo journal{};

    check(
        prepare_hole_image(image.text(), &layout),
        "start-marker-garbage image is prepared");
    check(
        begin_journal(image.text(), &journal),
        "start-marker-garbage journal is written");
    const std::uint64_t size_before = file_size(image.text());
    check(
        write_marker_slot(
            image.text(),
            journal.start + journal.length +
                static_cast<std::uint64_t>(IMGFMT_VDI_JOURNAL_MARKER_SIZE),
            static_cast<unsigned char>('X')),
        "start marker slot is overwritten with non-prefix garbage");

    check(
        open_status(image.text()) == IMG_STATUS_LAYOUT_ERROR,
        "non-prefix garbage in the start marker slot is rejected");
    check(
        file_size(image.text()) == size_before,
        "rejected non-prefix garbage leaves the file size unchanged");
}

void test_duplicate_block_map_is_rejected_without_truncation()
{
    TempImage image("duplicate-map");
    ImageLayout layout{};

    check(
        prepare_duplicate_block_map_image(image.text(), &layout),
        "duplicate-map image is prepared");
    const std::uint64_t size_before = file_size(image.text());
    check(
        size_before ==
            static_cast<std::uint64_t>(layout.offset_data) +
                (2ULL * static_cast<std::uint64_t>(layout.span)),
        "duplicate-map host size covers two block spans");

    check(
        open_status(image.text()) == IMG_STATUS_LAYOUT_ERROR,
        "duplicate block map is rejected");
    check(
        file_size(image.text()) == size_before,
        "rejected duplicate block map is not truncated");
}

} // namespace

int main()
{
    test_hole_image_opens_without_truncation();
    test_uncommitted_extension_is_truncated_to_block_map_end();
    test_valid_journal_rolls_forward();
    test_half_written_start_marker_rolls_back();
    test_half_written_apply_marker_rolls_back_without_replay();
    test_corrupt_journal_record_is_rejected_untouched();
    test_start_marker_first_byte_only_is_uncommitted_extension();
    test_apply_marker_first_byte_only_does_not_replay();
    test_non_prefix_garbage_in_start_marker_slot_is_rejected();
    test_duplicate_block_map_is_rejected_without_truncation();

    if (failures != 0) {
        std::cout << failures << " checks failed\n";
        return 1;
    }
    std::cout << "all journal recovery checks passed\n";
    return 0;
}
