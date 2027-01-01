#include "test_util.h"

#include "internal.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <vector>
extern "C" const img_plugin_desc* yumedisk_img_plugin_entry(void);

namespace {

constexpr std::uint32_t kSector = 512U;
constexpr std::uint32_t kGrainSectors = 128U;
constexpr std::uint64_t kGrainBytes = static_cast<std::uint64_t>(kGrainSectors) * kSector;
constexpr std::uint64_t kSmallSize = 1ULL * 1024ULL * 1024ULL;
constexpr std::uint64_t kIoSizedisk = 4ULL * 1024ULL * 1024ULL;

img_status open_vmdk_result(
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

img_status open_vmdk(
    const std::string& path,
    std::uint32_t flags,
    std::uint64_t create_size,
    img_instance* io)
{
    img_open_result result{};

    return open_vmdk_result(path, flags, create_size, io, &result);
}

img_status open_vmdk_sector(
    const std::string& path,
    std::uint32_t flags,
    std::uint64_t create_size,
    std::uint32_t sector_size,
    img_instance* io)
{
    img_open_request request{};
    img_open_result result{};

    request.path = path.c_str();
    request.open_flags = flags;
    request.sector_size = sector_size;
    request.create_size_bytes = create_size;
    result.struct_size = static_cast<std::uint32_t>(sizeof(result));
    result.image_state = IMG_IMAGE_STATE_UNKNOWN;
    return yumedisk_img_plugin_entry()->open(&request, io, &result);
}

bool read_file_all(const std::string& path, std::vector<std::uint8_t>* data)
{
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        return false;
    }
    data->assign(
        std::istreambuf_iterator<char>(stream),
        std::istreambuf_iterator<char>());
    return true;
}

std::vector<std::uint8_t> read_bytes(img_instance* io, std::uint64_t offset, std::size_t length)
{
    std::vector<std::uint8_t> data(length, 0U);

    if (byteio_read_at(&io->io, offset, data.data(), data.size()) != BYTEIO_STATUS_OK) {
        data.clear();
    }
    return data;
}

bool all_equal(const std::vector<std::uint8_t>& data, std::uint8_t value)
{
    return std::all_of(data.begin(), data.end(), [value](std::uint8_t byte) {
        return byte == value;
    });
}

bool write_bytes(img_instance* io, std::uint64_t offset, const void* data, std::size_t length)
{
    return byteio_write_at(&io->io, offset, data, length) == BYTEIO_STATUS_OK;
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

bool patch_u64(const std::string& path, std::uint64_t offset, std::uint64_t value)
{
    unsigned char raw[8];

    raw[0] = static_cast<unsigned char>(value & 0xffU);
    raw[1] = static_cast<unsigned char>((value >> 8U) & 0xffU);
    raw[2] = static_cast<unsigned char>((value >> 16U) & 0xffU);
    raw[3] = static_cast<unsigned char>((value >> 24U) & 0xffU);
    raw[4] = static_cast<unsigned char>((value >> 32U) & 0xffU);
    raw[5] = static_cast<unsigned char>((value >> 40U) & 0xffU);
    raw[6] = static_cast<unsigned char>((value >> 48U) & 0xffU);
    raw[7] = static_cast<unsigned char>((value >> 56U) & 0xffU);
    return patch_bytes(path, offset, raw, sizeof(raw));
}

bool patch_header_u32(const std::string& path, std::uint64_t offset, std::uint32_t value)
{
    return patch_u32(path, offset, value);
}

bool patch_header_u64(const std::string& path, std::uint64_t offset, std::uint64_t value)
{
    return patch_u64(path, offset, value);
}

std::uint32_t read_u32_file(const std::string& path, std::uint64_t offset)
{
    unsigned char raw[4] = { 0U, 0U, 0U, 0U };

    if (!read_file_at(path, offset, raw, sizeof(raw))) {
        return 0U;
    }
    return vmdk_read_le32(raw);
}

std::uint64_t read_u64_file(const std::string& path, std::uint64_t offset)
{
    unsigned char raw[8] = { 0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U };

    if (!read_file_at(path, offset, raw, sizeof(raw))) {
        return 0U;
    }
    return vmdk_read_le64(raw);
}

bool replace_descriptor(const std::string& path, const std::string& descriptor)
{
    constexpr std::size_t kDescriptorBytes = 20U * kSector;

    if (descriptor.size() > kDescriptorBytes) {
        return false;
    }
    std::vector<std::uint8_t> area(kDescriptorBytes, 0U);
    std::memcpy(area.data(), descriptor.data(), descriptor.size());
    return patch_bytes(path, 1U * kSector, area.data(), area.size());
}

std::string descriptor_text(const std::string& filename)
{
    return "# Disk DescriptorFile\n"
           "version=1\n"
           "CID=12345678\n"
           "parentCID=ffffffff\n"
           "createType=\"monolithicSparse\"\n"
           "\n"
           "# Extent description\n"
           "RW 2048 SPARSE \"" + filename + "\"\n"
           "\n"
           "# The Disk Data Base\n"
           "#DDB\n"
           "\n"
           "ddb.adapterType = \"ide\"\n"
           "ddb.geometry.cylinders = \"2\"\n"
           "ddb.geometry.heads = \"16\"\n"
           "ddb.geometry.sectors = \"63\"\n"
           "ddb.virtualHWVersion = \"4\"\n"
           "ddb.toolsVersion = \"2147483647\"\n";
}

std::string read_descriptor_text(const std::string& path)
{
    std::vector<std::uint8_t> area(20U * kSector, 0U);

    if (!read_file_at(path, 1U * kSector, area.data(), area.size())) {
        return {};
    }
    const auto terminator = std::find(area.begin(), area.end(), 0U);
    return std::string(area.begin(), terminator);
}

bool create_valid_image(const std::string& path, std::uint64_t size = kSmallSize)
{
    img_instance io{};

    if (open_vmdk(path, IMG_OPEN_FLAG_MUST_CREATE, size, &io) != IMG_STATUS_OK) {
        return false;
    }
    img_instance_close(&io);
    return true;
}

bool make_empty_file(const std::string& path)
{
    std::ofstream stream(path, std::ios::binary);

    stream.close();
    return std::filesystem::exists(path) &&
           file_size_of(path) == 0U;
}

bool resize_file(const std::string& path, std::uint64_t size)
{
    std::error_code error;

    std::filesystem::resize_file(path, size, error);
    return !error;
}

void test_descriptor()
{
    const img_plugin_desc* desc = yumedisk_img_plugin_entry();

    check(desc != nullptr, "vmdk plugin returns a descriptor");
    check(desc->abi_version == IMG_PLUGIN_ABI_VERSION, "vmdk plugin ABI version");
    check(desc->struct_size == sizeof(img_plugin_desc), "vmdk plugin descriptor size");
    check(desc->extension_count == 1U, "vmdk plugin declares one extension");
    check(std::strcmp(desc->extensions[0], ".vmdk") == 0, "vmdk plugin declares .vmdk");
}

void test_descriptor_parser()
{
    vmdk_descriptor parsed{};
    const std::string valid =
        "\xef\xbb\xbf# Disk DescriptorFile\r\n"
        "VERSION = 1\r\n"
        "cid=\"abcdef01\"\r\n"
        "parentCID=FFFFFFFF\r\n"
        "createType = \"monolithicSparse\"\r\n"
        "encoding=\"UTF-8\"\r\n"
        "\r\n"
        "# Extent description\r\n"
        "rw 2048 sparse \"disk.vmdk\"\r\n"
        "ddb.adapterType = \"ide\"\r\n"
        "ddb.geometry.cylinders = \"2\"\r\n"
        "ddb.geometry.heads = \"16\"\r\n"
        "ddb.geometry.sectors = \"63\"\r\n"
        "ddb.virtualHWVersion = \"4\"\r\n"
        "ddb.toolsVersion = \"2147483647\"\r\n"
        "ddb.uuid.image = \"01234567-89ab-cdef-0123-456789abcdef\"\r\n"
        "ddb.uuid.parent = \"00000000-0000-0000-0000-000000000000\"\r\n"
        "ddb.unknownKey = \"ignored\"\r\n";

    check(
        vmdk_descriptor_parse(valid.c_str(), valid.size(), &parsed) == IMG_STATUS_OK,
        "vmdk descriptor parses BOM, CRLF, case-insensitive keys and DDB");
    check(parsed.version == 1U, "vmdk descriptor version parsed");
    check(parsed.cid == 0xabcdef01U, "vmdk descriptor CID parsed");
    check(parsed.parent_cid == VMDK_CID_NO_PARENT, "vmdk descriptor parentCID parsed");
    check(std::strcmp(parsed.create_type, "monolithicsparse") == 0, "vmdk descriptor createType lowered");
    check(parsed.extent_count == 1U, "vmdk descriptor extent count");
    check(parsed.extents[0].access == VMDK_ACCESS_RW, "vmdk descriptor access parsed");
    check(parsed.extents[0].size_sectors == 2048U, "vmdk descriptor extent size parsed");
    check(std::strcmp(parsed.extents[0].type, "sparse") == 0, "vmdk descriptor extent type lowered");
    check(std::strcmp(parsed.extents[0].filename, "disk.vmdk") == 0, "vmdk descriptor filename parsed");
    check(parsed.ddb.has_cylinders && parsed.ddb.cylinders == 2U, "vmdk descriptor geometry parsed");
    check(parsed.ddb.has_uuid_image && parsed.ddb.uuid_image[0] == 0x01U, "vmdk descriptor UUID parsed");
    check(parsed.ddb.has_uuid_parent && vmdk_uuid_is_zero(parsed.ddb.uuid_parent), "vmdk descriptor zero parent UUID");

    auto expect_parse = [&](const std::string& text, img_status expected, const char* what) {
        vmdk_descriptor ignored{};

        check(
            vmdk_descriptor_parse(text.c_str(), text.size(), &ignored) == expected,
            what);
    };

    expect_parse("# Disk DescriptorFile\nversion=1\nCID=12345678\nparentCID=ffffffff\n", IMG_STATUS_LAYOUT_ERROR,
        "vmdk descriptor missing createType rejected");
    expect_parse(
        "version=1\nversion=1\nCID=12345678\nparentCID=ffffffff\ncreateType=\"monolithicSparse\"\nRW 2048 SPARSE \"a.vmdk\"\n",
        IMG_STATUS_LAYOUT_ERROR,
        "vmdk descriptor duplicate version rejected");
    expect_parse(
        "version=1\nCID=1234567z\nparentCID=ffffffff\ncreateType=\"monolithicSparse\"\nRW 2048 SPARSE \"a.vmdk\"\n",
        IMG_STATUS_LAYOUT_ERROR,
        "vmdk descriptor invalid CID rejected");
    expect_parse(
        "version=1\nCID=d0891cc\nparentCID=ffffffff\ncreateType=\"monolithicSparse\"\nRW 2048 SPARSE \"a.vmdk\"\n",
        IMG_STATUS_OK,
        "vmdk descriptor unpadded QEMU-style CID accepted");
    expect_parse(
        "version=1\nCID=ffffffff\nparentCID=ffffffff\ncreateType=\"monolithicSparse\"\nRW 2048 SPARSE \"a.vmdk\"\n",
        IMG_STATUS_LAYOUT_ERROR,
        "vmdk descriptor all-ones CID rejected");
    expect_parse(
        "version=1\nCID=12345678\nparentCID=ffffffff\ncreateType=\"monolithicSparse\"\nencoding=\"GBK\"\nRW 2048 SPARSE \"a.vmdk\"\n",
        IMG_STATUS_OK,
        "vmdk descriptor ASCII GBK encoding accepted");
    {
        auto expect_decoded_filename = [&](const std::string& encoding,
                                           const std::string& filename_bytes,
                                           const std::string& expected_utf8,
                                           const char* what) {
            vmdk_descriptor decoded{};
            const std::string text =
                "version=1\nCID=12345678\nparentCID=ffffffff\ncreateType=\"monolithicSparse\"\n"
                "encoding=\"" + encoding + "\"\nRW 2048 SPARSE \"" + filename_bytes + "\"\n";

            check(
                vmdk_descriptor_parse(text.c_str(), text.size(), &decoded) == IMG_STATUS_OK &&
                    decoded.extent_count == 1U &&
                    std::string(decoded.extents[0].filename) == expected_utf8,
                what);
        };

        expect_decoded_filename(
            "GBK",
            "\xb2\xe2\xca\xd4.vmdk",
            "\xe6\xb5\x8b\xe8\xaf\x95.vmdk",
            "vmdk descriptor GBK filename decodes to UTF-8");
        expect_decoded_filename(
            "cp936",
            "\xb2\xe2\xca\xd4.vmdk",
            "\xe6\xb5\x8b\xe8\xaf\x95.vmdk",
            "vmdk descriptor cp936 alias decodes as GBK");
        expect_decoded_filename(
            "windows-1252",
            "caf\xe9.vmdk",
            "caf\xc3\xa9.vmdk",
            "vmdk descriptor windows-1252 filename decodes to UTF-8");
        expect_decoded_filename(
            "Shift_JIS",
            "\x82\xa0.vmdk",
            "\xe3\x81\x82.vmdk",
            "vmdk descriptor Shift_JIS filename decodes to UTF-8");
        expect_decoded_filename(
            "shift-jis",
            "\x82\xa0.vmdk",
            "\xe3\x81\x82.vmdk",
            "vmdk descriptor shift-jis alias decodes as Shift_JIS");
        expect_decoded_filename(
            "Big5",
            "\xb4\xfa.vmdk",
            "\xe6\xb8\xac.vmdk",
            "vmdk descriptor Big5 filename decodes to UTF-8");
        expect_decoded_filename(
            "windows-950",
            "\xb4\xfa.vmdk",
            "\xe6\xb8\xac.vmdk",
            "vmdk descriptor windows-950 alias decodes as Big5");
        expect_decoded_filename(
            "utf8",
            "\xe6\xb5\x8b\xe8\xaf\x95.vmdk",
            "\xe6\xb5\x8b\xe8\xaf\x95.vmdk",
            "vmdk descriptor utf8 alias decodes as UTF-8");
        expect_decoded_filename(
            "us-ascii",
            "a.vmdk",
            "a.vmdk",
            "vmdk descriptor us-ascii alias accepted");
    }
    expect_parse(
        "version=1\nCID=12345678\nparentCID=ffffffff\ncreateType=\"monolithicSparse\"\nRW 2048 SPARSE \"\xe6\xb5\x8b\xe8\xaf\x95.vmdk\"\n",
        IMG_STATUS_OK,
        "vmdk descriptor UTF-8 filename accepted");
    expect_parse(
        "version=1\nCID=12345678\nparentCID=ffffffff\ncreateType=\"monolithicSparse\"\nencoding=\"\"\nRW 2048 SPARSE \"\xe6\xb5\x8b\xe8\xaf\x95.vmdk\"\n",
        IMG_STATUS_OK,
        "vmdk descriptor empty encoding decodes as UTF-8");
    expect_parse(
        "version=1\nCID=12345678\nparentCID=ffffffff\ncreateType=\"monolithicSparse\"\nRW 2048 SPARSE \"\xff.vmdk\"\n",
        IMG_STATUS_UNSUPPORTED,
        "vmdk descriptor invalid UTF-8 filename rejected");
    expect_parse(
        "version=1\nCID=12345678\nparentCID=ffffffff\ncreateType=\"monolithicSparse\"\nencoding=\"GBK\"\nRW 2048 SPARSE \"\xff.vmdk\"\n",
        IMG_STATUS_UNSUPPORTED,
        "vmdk descriptor invalid GBK sequence rejected");
    expect_parse(
        "version=1\nCID=12345678\nparentCID=ffffffff\ncreateType=\"monolithicSparse\"\nencoding=\"ASCII\"\nRW 2048 SPARSE \"\xff.vmdk\"\n",
        IMG_STATUS_UNSUPPORTED,
        "vmdk descriptor ASCII encoding rejects high bytes");
    for (const char* rejected : {
             "GB18030", "GB2312", "EUC-JP", "EUC-KR", "ISO-8859-1",
             "windows-1251", "UTF-7", "UTF-16", "utf-16le", "UTF-16BE",
             "cp1200", "windows-65001", "utf_8", "UTF.8", "UTF 8",
             "x-unknown-encoding" }) {
        const std::string text =
            "version=1\nCID=12345678\nparentCID=ffffffff\ncreateType=\"monolithicSparse\"\n"
            "encoding=\"" + std::string(rejected) + "\"\nRW 2048 SPARSE \"a.vmdk\"\n";

        expect_parse(
            text,
            IMG_STATUS_UNSUPPORTED,
            (std::string("vmdk descriptor rejects encoding ") + rejected).c_str());
    }
    expect_parse(
        "version=1\nCID=12345678\nparentCID=ffffffff\ncreateType=\"monolithicSparse\"\nRW 0 SPARSE \"a.vmdk\"\n",
        IMG_STATUS_LAYOUT_ERROR,
        "vmdk descriptor zero extent size rejected");
    expect_parse(
        "version=1\nCID=12345678\nparentCID=ffffffff\ncreateType=\"monolithicSparse\"\nRDONLY 2048 SPARSE \"a.vmdk\"\n",
        IMG_STATUS_OK,
        "vmdk descriptor read-only extent parsed");
    expect_parse(
        "version=1\nCID=12345678\nparentCID=ffffffff\ncreateType=\"monolithicSparse\"\nRW 2048 SPARSE a.vmdk\n",
        IMG_STATUS_LAYOUT_ERROR,
        "vmdk descriptor unquoted filename rejected");
    expect_parse(
        "version=1\nCID=12345678\nparentCID=ffffffff\ncreateType=\"monolithicSparse\"\n"
        "ddb.geometry.heads = \"x\"\nRW 2048 SPARSE \"a.vmdk\"\n",
        IMG_STATUS_LAYOUT_ERROR,
        "vmdk descriptor invalid DDB geometry rejected");
    expect_parse(
        "version=1\nCID=12345678\nparentCID=ffffffff\ncreateType=\"monolithicSparse\"\n"
        "ddb.uuid.parent = \"bad\"\nRW 2048 SPARSE \"a.vmdk\"\n",
        IMG_STATUS_LAYOUT_ERROR,
        "vmdk descriptor invalid DDB UUID rejected");
    expect_parse(
        "version=1\nCID=12345678\nparentCID=ffffffff\ncreateType=\"monolithicSparse\"\n"
        "bogusKey=\"x\"\nRW 2048 SPARSE \"a.vmdk\"\n",
        IMG_STATUS_LAYOUT_ERROR,
        "vmdk descriptor unknown top-level key rejected");

    {
        vmdk_sparse_header header{};
        unsigned char raw[VMDK_HEADER_SIZE];

        header.magic = VMDK_SPARSE_MAGIC;
        header.version = 2U;
        header.flags = VMDK_FLAG_NEWLINE_DETECT;
        header.capacity_sectors = 12345U;
        header.grain_size_sectors = 128U;
        header.descriptor_offset_sectors = 1U;
        header.descriptor_size_sectors = 20U;
        header.num_gtes_per_gt = 512U;
        header.rgd_offset_sectors = 21U;
        header.gd_offset_sectors = 30U;
        header.grain_offset_sectors = 128U;
        header.newline[0] = 0x0aU;
        header.newline[1] = 0x20U;
        header.newline[2] = 0x0dU;
        header.newline[3] = 0x0aU;
        vmdk_sparse_encode_header(&header, raw);
        vmdk_sparse_header decoded{};

        vmdk_sparse_decode_header(raw, &decoded);
        check(decoded.magic == VMDK_SPARSE_MAGIC, "vmdk header encode/decode magic");
        check(decoded.version == 2U, "vmdk header encode/decode version");
        check(decoded.capacity_sectors == 12345U, "vmdk header encode/decode capacity");
        check(decoded.grain_offset_sectors == 128U, "vmdk header encode/decode grain offset");
        check(decoded.rgd_offset_sectors == 21U && decoded.gd_offset_sectors == 30U,
            "vmdk header encode/decode GD offsets");
        check(std::memcmp(decoded.newline, "\x0a\x20\x0d\x0a", 4U) == 0,
            "vmdk header encode/decode newline bytes");
    }
}

void test_creation_boundaries()
{
    TempFile file("vmdk-create", ".vmdk");
    img_instance io{};
    vmdk_file_info info{};

    check(open_vmdk(file.text(), IMG_OPEN_FLAG_ALLOW_CREATE, 0U, &io) == IMG_STATUS_INVALID_ARGUMENT,
        "vmdk missing capacity rejected before ALLOW_CREATE");
    check(open_vmdk(file.text(), IMG_OPEN_FLAG_MUST_CREATE, 513U, &io) == IMG_STATUS_INVALID_ARGUMENT,
        "vmdk misaligned capacity rejected before MUST_CREATE");
    check(open_vmdk_sector(file.text(), IMG_OPEN_FLAG_MUST_CREATE, kSmallSize, 4096U, &io) ==
            IMG_STATUS_UNSUPPORTED,
        "vmdk rejects non-512 sector size");
    check(!std::filesystem::exists(file.path()), "invalid vmdk creation leaves no file");

    check(open_vmdk(file.text(), IMG_OPEN_FLAG_MUST_CREATE, kSmallSize, &io) == IMG_STATUS_OK,
        "vmdk creates 1 MiB monolithicSparse disk");
    check(io.io.size_bytes == kSmallSize, "vmdk size_bytes matches capacity");
    check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK, "vmdk get info after create");
    check(std::strcmp(info.create_type, "monolithicSparse") == 0, "vmdk createType info");
    check(info.capacity_sectors == 2048U, "vmdk capacity sectors");
    check(info.grain_size_sectors == kGrainSectors, "vmdk default grain is 64 KiB");
    check(info.num_gtes_per_gt == 512U, "vmdk numGTEsPerGT is 512");
    check(info.sparse_version == 1U && info.sparse_flags == 3U, "vmdk header version and flags");
    check(info.descriptor_offset_sectors == 1U, "vmdk descriptor starts at sector 1");
    check(info.descriptor_size_sectors == 20U, "vmdk descriptor spans 20 sectors");
    check(info.rgd_offset_sectors == 21U, "vmdk redundant GD offset");
    check(info.gd_offset_sectors == 26U, "vmdk primary GD offset");
    check(info.grain_offset_sectors == 128U, "vmdk first grain is grain aligned");
    check(info.gt_count == 1U && info.grain_count == 16U, "vmdk small image layout counts");
    check(info.allocated_grains == 0U, "vmdk new image has no allocated grains");
    check(info.host_size_bytes == 64U * 1024U, "vmdk initial host size is metadata size");
    check(info.cid != VMDK_CID_NO_PARENT, "vmdk CID avoids ffffffff");
    check(info.parent_cid == VMDK_CID_NO_PARENT, "vmdk parentCID is ffffffff");
    img_instance_close(&io);

    check(file_size_of(file.text()) == 64U * 1024U, "vmdk created file size");
    {
        unsigned char magic[4] = { 0U, 0U, 0U, 0U };

        check(read_file_at(file.text(), 0U, magic, sizeof(magic)) &&
                  std::memcmp(magic, "KDMV", 4U) == 0,
            "vmdk header magic is KDMV");
        check(read_u32_file(file.text(), VMDK_HEADER_OFFSET_VERSION) == 1U,
            "vmdk raw header version");
        check(read_u32_file(file.text(), VMDK_HEADER_OFFSET_FLAGS) == 3U,
            "vmdk raw header flags");
        check(read_u64_file(file.text(), VMDK_HEADER_OFFSET_CAPACITY) == 2048U,
            "vmdk raw header capacity");
        check(read_u64_file(file.text(), VMDK_HEADER_OFFSET_GRAIN_SIZE) == 128U,
            "vmdk raw header grain size");
        check(read_u64_file(file.text(), VMDK_HEADER_OFFSET_DESCRIPTOR_OFFSET) == 1U,
            "vmdk raw header descriptor offset");
        check(read_u64_file(file.text(), VMDK_HEADER_OFFSET_DESCRIPTOR_SIZE) == 20U,
            "vmdk raw header descriptor size");
        check(read_u32_file(file.text(), VMDK_HEADER_OFFSET_NUM_GTES_PER_GT) == 512U,
            "vmdk raw header numGTEsPerGT");
        check(read_u64_file(file.text(), VMDK_HEADER_OFFSET_RGD_OFFSET) == 21U,
            "vmdk raw header rgdOffset");
        check(read_u64_file(file.text(), VMDK_HEADER_OFFSET_GD_OFFSET) == 26U,
            "vmdk raw header gdOffset");
        check(read_u64_file(file.text(), VMDK_HEADER_OFFSET_OVERHEAD) == 128U,
            "vmdk raw header overHead");
        unsigned char newline[4] = { 0U, 0U, 0U, 0U };

        check(read_file_at(file.text(), VMDK_HEADER_OFFSET_NEWLINE, newline, sizeof(newline)) &&
                  std::memcmp(newline, "\x0a\x20\x0d\x0a", 4U) == 0,
            "vmdk raw header newline detection bytes");
        check(read_u32_file(file.text(), 26U * kSector) == 27U,
            "vmdk primary GD entry points to primary GT");
        check(read_u32_file(file.text(), 21U * kSector) == 22U,
            "vmdk redundant GD entry points to redundant GT");
    }
    {
        const std::string text = read_descriptor_text(file.text());

        check(text.find("createType=\"monolithicSparse\"") != std::string::npos,
            "vmdk embedded descriptor createType");
        check(text.find("parentCID=ffffffff") != std::string::npos,
            "vmdk embedded descriptor parentCID");
        check(text.find("RW 2048 SPARSE \"") != std::string::npos,
            "vmdk embedded descriptor extent line");
        check(text.find("ddb.adapterType = \"ide\"") != std::string::npos,
            "vmdk embedded descriptor adapterType");
        check(text.find("ddb.uuid.image = \"") != std::string::npos,
            "vmdk embedded descriptor image UUID");
    }

    {
        const std::vector<std::uint8_t> before = [&]() {
            std::vector<std::uint8_t> data;
            read_file_all(file.text(), &data);
            return data;
        }();
        std::vector<std::uint8_t> after;

        check(open_vmdk(file.text(), IMG_OPEN_FLAG_MUST_CREATE, kSmallSize, &io) ==
                IMG_STATUS_ALREADY_EXISTS,
            "vmdk MUST_CREATE rejects existing file");
        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY, 0U, &io) ==
                IMG_STATUS_OK,
            "vmdk read-only open ok");
        img_instance_close(&io);
        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR, 0U, &io) ==
                IMG_STATUS_OK,
            "vmdk SAFE_REPAIR opens a valid existing image");
        img_instance_close(&io);
        check(open_vmdk(file.text(), IMG_OPEN_FLAG_ALLOW_CREATE, 0U, &io) == IMG_STATUS_OK,
            "vmdk ALLOW_CREATE existing needs no creation size");
        img_instance_close(&io);
        read_file_all(file.text(), &after);
        check(before == after, "vmdk failed/reopen paths leave image bytes unchanged");
    }

    {
        TempFile safe_repair("vmdk-safe-repair", ".vmdk");

        check(open_vmdk(
                  safe_repair.text(),
                  IMG_OPEN_FLAG_MUST_CREATE | IMG_OPEN_FLAG_SAFE_REPAIR,
                  kSmallSize,
                  &io) == IMG_STATUS_UNSUPPORTED,
            "vmdk MUST_CREATE with SAFE_REPAIR unsupported");
        check(!std::filesystem::exists(safe_repair.path()),
            "vmdk SAFE_REPAIR rejection creates no file");
    }

    {
        TempFile empty("vmdk-existing-empty", ".vmdk");

        check(make_empty_file(empty.text()), "vmdk creates empty pre-existing file");
        check(open_vmdk(empty.text(), IMG_OPEN_FLAG_ALLOW_CREATE, 0U, &io) ==
                IMG_STATUS_INVALID_ARGUMENT,
            "vmdk ALLOW_CREATE existing empty rejects invalid creation size");
        check(std::filesystem::exists(empty.path()) && file_size_of(empty.text()) == 0U,
            "vmdk keeps pre-existing empty file on rejected creation");
        check(open_vmdk(empty.text(), IMG_OPEN_FLAG_ALLOW_CREATE, kSmallSize, &io) == IMG_STATUS_OK,
            "vmdk ALLOW_CREATE initializes existing empty file");
        check(io.io.size_bytes == kSmallSize, "vmdk initialized empty file capacity");
        img_instance_close(&io);
        check(file_size_of(empty.text()) == 64U * 1024U, "vmdk initialized empty file becomes valid");
    }
}

void test_io_and_sparse_semantics()
{
    TempFile file("vmdk-io", ".vmdk");
    img_instance io{};
    vmdk_file_info info{};
    std::vector<std::uint8_t> pattern(100U);
    std::vector<std::uint8_t> cross(1024U);
    std::vector<std::uint8_t> full_grain(kGrainBytes, 0x3cU);

    for (std::size_t i = 0U; i < pattern.size(); ++i) {
        pattern[i] = static_cast<std::uint8_t>(0xabU + (i % 7U));
    }
    for (std::size_t i = 0U; i < cross.size(); ++i) {
        cross[i] = static_cast<std::uint8_t>((i * 3U) & 0xffU);
    }

    check(open_vmdk(file.text(), IMG_OPEN_FLAG_MUST_CREATE, kIoSizedisk, &io) == IMG_STATUS_OK,
        "vmdk creates 4 MiB disk for IO");
    check(read_bytes(&io, 0U, 4096U) == std::vector<std::uint8_t>(4096U, 0U),
        "vmdk unallocated region reads zero");
    check(write_bytes(&io, 1000U, pattern.data(), pattern.size()),
        "vmdk partial write on unallocated grain");
    {
        const std::vector<std::uint8_t> data = read_bytes(&io, 0U, 2048U);

        check(data.size() == 2048U, "vmdk partial write readback");
        check(std::all_of(data.begin(), data.begin() + 1000, [](std::uint8_t b) { return b == 0U; }),
            "vmdk partial write zeroes head of new grain");
        check(std::equal(pattern.begin(), pattern.end(), data.begin() + 1000),
            "vmdk partial write data matches");
        check(std::all_of(data.begin() + 1100, data.end(), [](std::uint8_t b) { return b == 0U; }),
            "vmdk partial write zeroes tail of new grain");
    }
    check(file_size_of(file.text()) == 128U * 1024U, "vmdk allocates one 64 KiB grain");
    check(read_u32_file(file.text(), 27U * kSector) == 128U, "vmdk primary GTE points to first grain");
    check(read_u32_file(file.text(), 22U * kSector) == 128U, "vmdk redundant GTE points to first grain");

    check(write_bytes(&io, kGrainBytes - 512U, cross.data(), cross.size()),
        "vmdk write spans grain boundary");
    {
        const std::vector<std::uint8_t> data = read_bytes(&io, kGrainBytes - 512U, cross.size());

        check(data == cross, "vmdk cross-grain write matches");
        check(all_equal(read_bytes(&io, kGrainBytes - 1024U, 512U), 0U),
            "vmdk cross-grain preceding bytes stay zero");
        check(all_equal(read_bytes(&io, kGrainBytes + 512U, 512U), 0U),
            "vmdk cross-grain following bytes stay zero");
    }
    check(file_size_of(file.text()) == 192U * 1024U, "vmdk allocates two grains");
    check(read_u32_file(file.text(), 27U * kSector + 4U) == 256U, "vmdk second GTE value");
    check(read_u32_file(file.text(), 22U * kSector + 4U) == 256U, "vmdk second redundant GTE value");

    check(write_bytes(&io, 2U * kGrainBytes, full_grain.data(), full_grain.size()),
        "vmdk full grain write on unallocated grain");
    check(all_equal(read_bytes(&io, 2U * kGrainBytes, full_grain.size()), 0x3cU),
        "vmdk full grain write matches");

    check(byteio_fill_range(&io.io, 3U * kGrainBytes + 123U, 100000U, 0x5aU) == BYTEIO_STATUS_OK,
        "vmdk fill_range spanning two grains");
    {
        const std::vector<std::uint8_t> data =
            read_bytes(&io, 3U * kGrainBytes + 123U, 100000U);

        check(all_equal(data, 0x5aU), "vmdk fill_range data matches");
        check(all_equal(read_bytes(&io, 3U * kGrainBytes, 123U), 0U),
            "vmdk fill_range leaves preceding bytes zero");
        check(all_equal(read_bytes(&io, 3U * kGrainBytes + 123U + 100000U, 4096U), 0U),
            "vmdk fill_range leaves following bytes zero");
    }
    check(all_equal(read_bytes(&io, 6U * kGrainBytes, 8192U), 0U),
        "vmdk unallocated grain 6 still reads zero");

    check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK, "vmdk info before flush");
    check(info.allocated_grains == 5U, "vmdk tracks five allocated grains");
    check(info.host_size_bytes == 393216U, "vmdk host size after five grains");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk flush succeeds");
    img_instance_close(&io);

    check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "vmdk reopens after flush");
    check(io.io.size_bytes == kIoSizedisk, "vmdk reopened size_bytes");
    check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK, "vmdk reopened info");
    check(info.allocated_grains == 5U, "vmdk reopened allocated count");
    {
        const std::vector<std::uint8_t> data = read_bytes(&io, 1000U, pattern.size());

        check(data == pattern, "vmdk reopened partial write data");
    }
    check(all_equal(read_bytes(&io, 2U * kGrainBytes, full_grain.size()), 0x3cU),
        "vmdk reopened full grain data");
    check(all_equal(read_bytes(&io, 3U * kGrainBytes + 123U, 100000U), 0x5aU),
        "vmdk reopened fill data");
    check(all_equal(read_bytes(&io, 6U * kGrainBytes, 4096U), 0U),
        "vmdk reopened unallocated region reads zero");

    check(byteio_write_at(&io.io, kIoSizedisk, pattern.data(), 1U) == BYTEIO_STATUS_OUT_OF_RANGE,
        "vmdk write at end rejected");
    check(byteio_read_at(&io.io, kIoSizedisk - 1U, pattern.data(), 2U) == BYTEIO_STATUS_OUT_OF_RANGE,
        "vmdk read crossing end rejected");
    check(byteio_fill_range(&io.io, kIoSizedisk, 1U, 0U) == BYTEIO_STATUS_OUT_OF_RANGE,
        "vmdk fill at end rejected");
    check(img_instance_resize(&io, kIoSizedisk * 2U) == IMG_STATUS_OK &&
              io.io.size_bytes == kIoSizedisk * 2U,
        "vmdk monolithicSparse resize grow succeeds");
    check(img_instance_resize(&io, kIoSizedisk) == IMG_STATUS_OK &&
              io.io.size_bytes == kIoSizedisk,
        "vmdk monolithicSparse resize shrink succeeds");
    check(img_instance_resize(&io, kIoSizedisk) == IMG_STATUS_OK,
        "vmdk same-size resize succeeds");
    check(io.io.size_bytes == kIoSizedisk, "vmdk resize keeps requested size");

    {
        const std::vector<std::uint8_t> before = [&]() {
            std::vector<std::uint8_t> data;
            read_file_all(file.text(), &data);
            return data;
        }();
        std::vector<std::uint8_t> after;

        img_instance_close(&io);
        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY, 0U, &io) ==
                IMG_STATUS_OK,
            "vmdk opens read-only");
        check(read_bytes(&io, 1000U, pattern.size()) == pattern, "vmdk read-only reads data");
        check(byteio_write_at(&io.io, 0U, pattern.data(), pattern.size()) == BYTEIO_STATUS_READ_ONLY,
            "vmdk read-only rejects write");
        check(byteio_fill_range(&io.io, 0U, 10U, 0U) == BYTEIO_STATUS_READ_ONLY,
            "vmdk read-only rejects fill");
        check(img_instance_resize(&io, kIoSizedisk) == IMG_STATUS_UNSUPPORTED,
            "vmdk read-only rejects resize");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk read-only flush succeeds");
        img_instance_close(&io);
        read_file_all(file.text(), &after);
        check(before == after, "vmdk read-only operations do not modify file");
    }
}

void test_standard_layouts_and_open_existing()
{
    {
        TempFile file("vmdk-64m", ".vmdk");
        img_instance io{};
        vmdk_file_info info{};
        constexpr std::uint64_t kSize = 64ULL * 1024ULL * 1024ULL;

        check(open_vmdk(file.text(), IMG_OPEN_FLAG_MUST_CREATE, kSize, &io) == IMG_STATUS_OK,
            "vmdk creates 64 MiB disk");
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK, "vmdk 64 MiB info");
        check(info.capacity_sectors == 131072U, "vmdk 64 MiB capacity sectors");
        check(info.gt_count == 2U && info.grain_count == 1024U, "vmdk 64 MiB GT and grain counts");
        check(info.rgd_offset_sectors == 21U, "vmdk 64 MiB rgdOffset matches VirtualBox");
        check(info.gd_offset_sectors == 30U, "vmdk 64 MiB gdOffset matches VirtualBox");
        check(info.grain_offset_sectors == 128U, "vmdk 64 MiB overHead matches VirtualBox");
        check(info.host_size_bytes == 64U * 1024U, "vmdk 64 MiB initial file size");
        img_instance_close(&io);
        check(read_u32_file(file.text(), 30U * kSector) == 31U, "vmdk 64 MiB GD entry 0");
        check(read_u32_file(file.text(), 30U * kSector + 4U) == 35U, "vmdk 64 MiB GD entry 1");
        check(read_u32_file(file.text(), 21U * kSector) == 22U, "vmdk 64 MiB redundant GD entry 0");
        check(read_u32_file(file.text(), 21U * kSector + 4U) == 26U, "vmdk 64 MiB redundant GD entry 1");
    }

    {
        TempFile file("vmdk-qemu-like", ".vmdk");
        img_instance io{};
        const std::string filename = std::filesystem::path(file.text()).filename().string();
        const std::string descriptor =
            "version=1\r\n"
            "CID=89abcdef\r\n"
            "parentCID=ffffffff\r\n"
            "createType=\"monolithicSparse\"\r\n"
            "encoding=\"UTF-8\"\r\n"
            "\r\n"
            "RW 2048 SPARSE \"" + filename + "\"\r\n"
            "\r\n"
            "#DDB\r\n"
            "ddb.adapterType = \"lsilogic\"\r\n"
            "ddb.geometry.cylinders = \"2\"\r\n"
            "ddb.geometry.heads = \"16\"\r\n"
            "ddb.geometry.sectors = \"63\"\r\n"
            "ddb.virtualHWVersion = \"4\"\r\n"
            "ddb.uuid.image = \"01234567-89ab-cdef-0123-456789abcdef\"\r\n"
            "ddb.uuid.parent = \"00000000-0000-0000-0000-000000000000\"\r\n"
            "ddb.custom = \"ignored\"\r\n";

        check(create_valid_image(file.text()), "vmdk creates image for descriptor replacement");
        check(replace_descriptor(file.text(), descriptor), "vmdk replaces embedded descriptor");
        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
            "vmdk opens QEMU/VirtualBox-style descriptor");
        check(io.io.size_bytes == kSmallSize, "vmdk converted descriptor size");
        img_instance_close(&io);
    }

    {
        TempFile file("vmdk-flags1", ".vmdk");
        img_instance io{};
        vmdk_file_info info{};
        constexpr std::uint64_t kFileSize = 256U * kSector;
        std::vector<std::uint8_t> raw(kFileSize, 0U);
        const std::string descriptor =
            "# Disk DescriptorFile\n"
            "version=1\n"
            "CID=00000001\n"
            "parentCID=ffffffff\n"
            "createType=\"monolithicSparse\"\n"
            "RW 2048 SPARSE \"sample.vmdk\"\n";
        unsigned char header[VMDK_HEADER_SIZE];

        std::memset(header, 0, sizeof(header));
        auto put32 = [&](std::size_t offset, std::uint32_t value) {
            header[offset + 0U] = static_cast<unsigned char>(value & 0xffU);
            header[offset + 1U] = static_cast<unsigned char>((value >> 8U) & 0xffU);
            header[offset + 2U] = static_cast<unsigned char>((value >> 16U) & 0xffU);
            header[offset + 3U] = static_cast<unsigned char>((value >> 24U) & 0xffU);
        };
        auto put64 = [&](std::size_t offset, std::uint64_t value) {
            for (std::size_t i = 0U; i < 8U; ++i) {
                header[offset + i] = static_cast<unsigned char>((value >> (8U * i)) & 0xffU);
            }
        };

        std::memcpy(header + 0U, "KDMV", 4U);
        put32(4U, 1U);
        put32(8U, VMDK_FLAG_NEWLINE_DETECT);
        put64(12U, 2048U);
        put64(20U, 128U);
        put64(28U, 1U);
        put64(36U, 20U);
        put32(44U, 512U);
        put64(48U, 0U);
        put64(56U, 21U);
        put64(64U, 128U);
        std::memcpy(raw.data(), header, sizeof(header));
        std::memcpy(raw.data() + kSector, descriptor.data(), descriptor.size());
        raw[21U * kSector + 0U] = 22U;
        // GTE 0 points to grain at sector 128; grain 0 contains 0x77.
        raw[22U * kSector + 0U] = 128U;
        std::memset(raw.data() + 128U * kSector, 0x77, static_cast<std::size_t>(kGrainBytes));

        std::ofstream out(file.path(), std::ios::binary);
        out.write(reinterpret_cast<const char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
        out.close();
        check(file_size_of(file.text()) == kFileSize, "vmdk writes flags=1 sample file");

        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
            "vmdk opens image without redundant GD/GT");
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK, "vmdk flags=1 info");
        check(info.allocated_grains == 1U && info.sparse_flags == 1U, "vmdk flags=1 metadata");
        check(all_equal(read_bytes(&io, 0U, 4096U), 0x77U), "vmdk flags=1 reads existing grain");
        check(all_equal(read_bytes(&io, kGrainBytes, 4096U), 0U), "vmdk flags=1 reads unallocated zero");
        {
            const std::vector<std::uint8_t> data(4096U, 0x42U);

            check(write_bytes(&io, kGrainBytes, data.data(), data.size()),
                "vmdk flags=1 allocates new grain");
        }
        check(all_equal(read_bytes(&io, kGrainBytes, 4096U), 0x42U), "vmdk flags=1 new grain data");
        check(file_size_of(file.text()) == 384U * kSector, "vmdk flags=1 appends at grain boundary");
        img_instance_close(&io);
        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
            "vmdk flags=1 reopens after write");
        check(all_equal(read_bytes(&io, kGrainBytes, 4096U), 0x42U), "vmdk flags=1 reopened data");
        img_instance_close(&io);
    }

    {
        TempFile file("vmdk-version2", ".vmdk");
        img_instance io{};

        check(create_valid_image(file.text()), "vmdk creates image for version 2 test");
        check(patch_header_u32(file.text(), VMDK_HEADER_OFFSET_VERSION, 2U),
            "vmdk patches header version to 2");
        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
            "vmdk opens header version 2 without zeroed-grain flag");
        img_instance_close(&io);
    }
}

void test_invalid_images()
{
    {
        TempFile empty("vmdk-empty", ".vmdk");
        TempFile garbage("vmdk-garbage", ".vmdk");
        TempFile short_file("vmdk-short", ".vmdk");
        TempFile cowd("vmdk-cowd", ".vmdk");
        TempFile text("vmdk-text", ".vmdk");
        img_instance io{};
        std::vector<std::uint8_t> content;

        check(make_empty_file(empty.text()), "vmdk writes empty file");
        check(open_vmdk(empty.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects empty file");

        content.assign(4096U, 0U);
        std::memcpy(content.data(), "not a vmdk image", 16U);
        std::ofstream(garbage.path(), std::ios::binary)
            .write(reinterpret_cast<const char*>(content.data()),
                static_cast<std::streamsize>(content.size()));
        check(open_vmdk(garbage.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects unknown magic");

        content.assign(100U, 0U);
        std::memcpy(content.data(), "KDMV", 4U);
        std::ofstream(short_file.path(), std::ios::binary)
            .write(reinterpret_cast<const char*>(content.data()),
                static_cast<std::streamsize>(content.size()));
        check(open_vmdk(short_file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects truncated header");

        content.assign(2048U, 0U);
        std::memcpy(content.data(), "COWD", 4U);
        std::ofstream(cowd.path(), std::ios::binary)
            .write(reinterpret_cast<const char*>(content.data()),
                static_cast<std::streamsize>(content.size()));
        check(open_vmdk(cowd.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                IMG_STATUS_UNSUPPORTED,
            "vmdk rejects COWD/vmfsSparse");

        const std::string descriptor = descriptor_text("disk.vmdk");
        std::ofstream(text.path(), std::ios::binary)
            .write(descriptor.data(), static_cast<std::streamsize>(descriptor.size()));
        check(open_vmdk(text.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                IMG_STATUS_UNSUPPORTED,
            "vmdk rejects standalone text descriptor");
    }

    auto expect_corrupt = [](TempFile& file, const char* what) {
        img_instance io{};

        check(create_valid_image(file.text()), std::string("vmdk creates image for ") + what);
        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
            std::string("vmdk baseline opens for ") + what);
        img_instance_close(&io);
    };

    {
        TempFile file("vmdk-header-version3", ".vmdk");
        img_instance io{};

        expect_corrupt(file, "header version 3");
        check(patch_header_u32(file.text(), VMDK_HEADER_OFFSET_VERSION, 3U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_UNSUPPORTED,
            "vmdk rejects streamOptimized header version 3");
    }
    {
        TempFile file("vmdk-header-version4", ".vmdk");
        img_instance io{};

        expect_corrupt(file, "header version 4");
        check(patch_header_u32(file.text(), VMDK_HEADER_OFFSET_VERSION, 4U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects unknown header version");
    }
    {
        TempFile file("vmdk-flags", ".vmdk");
        img_instance io{};

        expect_corrupt(file, "header flags");
        check(patch_header_u32(file.text(), VMDK_HEADER_OFFSET_FLAGS, 0x7U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects zeroed-grain flag on version 1 header");
        check(patch_header_u32(file.text(), VMDK_HEADER_OFFSET_FLAGS, 0x10001U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_UNSUPPORTED,
            "vmdk rejects compressed flag");
        check(patch_header_u32(file.text(), VMDK_HEADER_OFFSET_FLAGS, 0x20003U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_UNSUPPORTED,
            "vmdk rejects markers flag");
        check(patch_header_u32(file.text(), VMDK_HEADER_OFFSET_FLAGS, 0x8U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_UNSUPPORTED,
            "vmdk rejects unknown flag bit");
    }
    {
        TempFile file("vmdk-grain", ".vmdk");
        img_instance io{};

        expect_corrupt(file, "header grain size");
        check(patch_header_u64(file.text(), VMDK_HEADER_OFFSET_GRAIN_SIZE, 8U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects grain size 8 sectors");
        check(patch_header_u64(file.text(), VMDK_HEADER_OFFSET_GRAIN_SIZE, 9U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects non-power-of-two grain size");
        check(patch_header_u64(file.text(), VMDK_HEADER_OFFSET_GRAIN_SIZE, 0U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects zero grain size");
        check(patch_header_u32(file.text(), VMDK_HEADER_OFFSET_NUM_GTES_PER_GT, 1024U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects numGTEsPerGT != 512");
        check(patch_header_u32(file.text(), VMDK_HEADER_OFFSET_NUM_GTES_PER_GT, 0U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects zero numGTEsPerGT");
    }
    {
        TempFile file("vmdk-header-capacity", ".vmdk");
        img_instance io{};

        expect_corrupt(file, "header capacity");
        check(patch_header_u64(file.text(), VMDK_HEADER_OFFSET_CAPACITY, 0U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects zero header capacity");
        check(patch_header_u64(file.text(), VMDK_HEADER_OFFSET_CAPACITY, 2047U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects descriptor/header capacity mismatch");
    }
    {
        TempFile file("vmdk-header-offsets", ".vmdk");
        img_instance io{};

        expect_corrupt(file, "header offsets");
        check(patch_header_u64(file.text(), VMDK_HEADER_OFFSET_DESCRIPTOR_OFFSET, 0U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects descriptorOffset 0");
        check(patch_header_u64(file.text(), VMDK_HEADER_OFFSET_DESCRIPTOR_OFFSET, 0U) &&
                  patch_header_u64(file.text(), VMDK_HEADER_OFFSET_DESCRIPTOR_OFFSET, 1U) &&
                  patch_header_u64(file.text(), VMDK_HEADER_OFFSET_DESCRIPTOR_SIZE, 0U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects descriptorSize 0");
        check(patch_header_u64(file.text(), VMDK_HEADER_OFFSET_DESCRIPTOR_SIZE, 20U) &&
                  patch_header_u64(file.text(), VMDK_HEADER_OFFSET_GD_OFFSET, 0U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects gdOffset 0");
        check(patch_header_u64(file.text(), VMDK_HEADER_OFFSET_GD_OFFSET, 26U) &&
                  patch_header_u64(file.text(), VMDK_HEADER_OFFSET_RGD_OFFSET, 0U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects missing redundant GD offset");
        check(patch_header_u64(file.text(), VMDK_HEADER_OFFSET_RGD_OFFSET, 21U) &&
                  patch_header_u64(file.text(), VMDK_HEADER_OFFSET_OVERHEAD, 0U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects zero overHead");
        check(patch_header_u64(file.text(), VMDK_HEADER_OFFSET_OVERHEAD, 129U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects unaligned overHead");
        check(patch_header_u64(file.text(), VMDK_HEADER_OFFSET_OVERHEAD, 32U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects overHead inside metadata");
        check(patch_header_u64(file.text(), VMDK_HEADER_OFFSET_OVERHEAD, 128U) &&
                  patch_header_u64(file.text(), VMDK_HEADER_OFFSET_GD_OFFSET, 26U) &&
                  patch_header_u64(file.text(), VMDK_HEADER_OFFSET_RGD_OFFSET, 21U) &&
                  patch_header_u64(file.text(), VMDK_HEADER_OFFSET_GD_OFFSET, 26U),
            "vmdk restores header offsets");
    }
    {
        TempFile file("vmdk-truncated", ".vmdk");
        img_instance io{};

        expect_corrupt(file, "truncated file");
        check(resize_file(file.text(), kSector) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects header-only file");
        check(resize_file(file.text(), 64U * 1023U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects non-sector-aligned file size");
        check(resize_file(file.text(), 0U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects truncated-to-empty file");
    }
    {
        TempFile file("vmdk-truncated-grain", ".vmdk");
        img_instance io{};
        const std::vector<std::uint8_t> data(kGrainBytes, 0x11U);

        check(create_valid_image(file.text()), "vmdk creates image for grain truncation test");
        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
            "vmdk opens for grain truncation test");
        check(write_bytes(&io, 0U, data.data(), data.size()), "vmdk writes one grain");
        img_instance_close(&io);
        check(file_size_of(file.text()) == 256U * kSector, "vmdk one grain file size");
        check(resize_file(file.text(), 192U * kSector) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects allocated grain truncated mid-grain");
    }
}

void test_descriptor_corruptions()
{
    auto expect = [&](TempFile& file, const std::string& descriptor, img_status expected, const char* what) {
        img_instance io{};

        remove_quiet(file.path());
        check(create_valid_image(file.text()), std::string("vmdk creates image for ") + what);
        check(replace_descriptor(file.text(), descriptor), std::string("vmdk patches descriptor for ") + what);
        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == expected, what);
        if (expected == IMG_STATUS_OK) {
            img_instance_close(&io);
        }
    };

    {
        TempFile file("vmdk-desc-createtype", ".vmdk");
        std::string text = descriptor_text("disk.vmdk");

        for (const char* type : { "bogus", "monolithicFlat", "streamOptimized", "twoGbMaxExtentSparse" }) {
            std::string changed = text;
            const auto pos = changed.find("monolithicSparse");
            changed.replace(pos, std::strlen("monolithicSparse"), type);
            expect(file, changed, IMG_STATUS_UNSUPPORTED,
                (std::string("vmdk rejects createType ") + type).c_str());
        }
    }
    {
        TempFile file("vmdk-desc-version", ".vmdk");
        std::string changed = descriptor_text("disk.vmdk");

        changed.replace(changed.find("version=1"), 9U, "version=2");
        expect(file, changed, IMG_STATUS_UNSUPPORTED, "vmdk rejects descriptor version 2");
    }
    {
        TempFile file("vmdk-desc-cid", ".vmdk");
        std::string changed = descriptor_text("disk.vmdk");

        changed.replace(changed.find("CID=12345678"), 12U, "CID=ffffffff");
        expect(file, changed, IMG_STATUS_LAYOUT_ERROR, "vmdk rejects CID ffffffff");
        changed = descriptor_text("disk.vmdk");
        changed.replace(changed.find("CID=12345678"), 12U, "CID=1234567z");
        expect(file, changed, IMG_STATUS_LAYOUT_ERROR, "vmdk rejects malformed CID");
        changed = descriptor_text("disk.vmdk");
        changed.erase(changed.find("CID=12345678\n"), 12U);
        expect(file, changed, IMG_STATUS_LAYOUT_ERROR, "vmdk rejects missing CID");
        changed = descriptor_text("disk.vmdk");
        changed.erase(changed.find("version=1\n"), 10U);
        expect(file, changed, IMG_STATUS_LAYOUT_ERROR, "vmdk rejects missing version");
        changed = descriptor_text("disk.vmdk");
        changed.insert(changed.find("\n"), "\nversion=1");
        expect(file, changed, IMG_STATUS_LAYOUT_ERROR, "vmdk rejects duplicate version");
    }
    {
        TempFile file("vmdk-desc-parent", ".vmdk");
        std::string changed = descriptor_text("disk.vmdk");

        changed.replace(changed.find("parentCID=ffffffff"), 18U, "parentCID=fffffffe");
        expect(file, changed, IMG_STATUS_NOT_FOUND, "vmdk child parentCID without parent reports NOT_FOUND");
        changed = descriptor_text("disk.vmdk");
        changed.replace(changed.find("parentCID=ffffffff"), 18U,
            "parentCID=ffffffff\nparentFileNameHint=\"base.vmdk\"");
        expect(file, changed, IMG_STATUS_NOT_FOUND, "vmdk missing parent hint reports NOT_FOUND");
        changed = descriptor_text("disk.vmdk");
        changed.replace(changed.find("parentCID=ffffffff"), 18U,
            "parentCID=ffffffff\nchangeTrackPath=\"cbt\"");
        expect(file, changed, IMG_STATUS_UNSUPPORTED, "vmdk rejects changeTrackPath");
        changed = descriptor_text("disk.vmdk");
        changed += "ddb.uuid.parent = \"01234567-89ab-cdef-0123-456789abcdef\"\n";
        expect(file, changed, IMG_STATUS_NOT_FOUND, "vmdk missing DDB UUID parent reports NOT_FOUND");
        changed = descriptor_text("disk.vmdk");
        changed += "ddb.uuid.parent = \"00000000-0000-0000-0000-000000000000\"\n";
        expect(file, changed, IMG_STATUS_OK, "vmdk accepts zero parent UUID");
        changed = descriptor_text("disk.vmdk");
        changed.replace(changed.find("version=1\n"), 10U,
            "version=1\nencoding=\"GBK\"\n");
        expect(file, changed, IMG_STATUS_OK, "vmdk accepts ASCII GBK descriptor encoding");
    }
    {
        TempFile file("vmdk-desc-extent", ".vmdk");
        std::string changed = descriptor_text("disk.vmdk");

        changed.replace(changed.find("RW 2048 SPARSE"), 14U, "RW 2047 SPARSE");
        expect(file, changed, IMG_STATUS_LAYOUT_ERROR, "vmdk rejects descriptor extent size mismatch");
        changed = descriptor_text("disk.vmdk");
        changed.replace(changed.find("RW 2048 SPARSE"), 14U, "RW 2048 FLAT");
        expect(file, changed, IMG_STATUS_UNSUPPORTED, "vmdk rejects FLAT extent");
        changed = descriptor_text("disk.vmdk");
        changed.replace(changed.find("RW 2048 SPARSE"), 14U, "RW 2048 FOO");
        expect(file, changed, IMG_STATUS_LAYOUT_ERROR, "vmdk rejects unknown extent type");
        changed = descriptor_text("disk.vmdk");
        changed.replace(changed.find("RW 2048 SPARSE"), 14U, "RDONLY 2048 SPARSE");
        expect(file, changed, IMG_STATUS_UNSUPPORTED, "vmdk rejects RDONLY extent");
        changed = descriptor_text("disk.vmdk");
        changed.replace(changed.find("RW 2048 SPARSE"), 14U, "NOACCESS 2048 SPARSE");
        expect(file, changed, IMG_STATUS_UNSUPPORTED, "vmdk rejects NOACCESS extent");
        changed = descriptor_text("disk.vmdk");
        changed.replace(changed.find("\"disk.vmdk\""), 11U, "disk.vmdk");
        expect(file, changed, IMG_STATUS_LAYOUT_ERROR, "vmdk rejects unquoted extent filename");
        changed = descriptor_text("disk.vmdk");
        changed += "RW 2048 SPARSE \"second.vmdk\"\n";
        expect(file, changed, IMG_STATUS_LAYOUT_ERROR, "vmdk rejects multiple extents");
        changed = descriptor_text("disk.vmdk");
        changed.replace(changed.find("ddb.geometry.heads = \"16\""), 24U, "ddb.geometry.heads = \"x\"");
        expect(file, changed, IMG_STATUS_LAYOUT_ERROR, "vmdk rejects malformed DDB geometry");
    }
    {
        TempFile file("vmdk-desc-nul", ".vmdk");
        img_instance io{};
        std::vector<std::uint8_t> area(20U * kSector, 0U);
        const std::string descriptor = descriptor_text("disk.vmdk");

        check(create_valid_image(file.text()), "vmdk creates image for descriptor NUL test");
        std::memcpy(area.data(), descriptor.data(), std::min(descriptor.size(), area.size() - 8U));
        const std::size_t nul_pos = std::strlen("version=1\n");
        area[nul_pos] = 0U;
        std::memcpy(area.data() + nul_pos + 1U, "junk", 4U);
        check(patch_bytes(file.text(), kSector, area.data(), area.size()), "vmdk injects descriptor NUL");
        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects non-zero data after descriptor NUL");
    }
}

void test_gd_gt_corruptions()
{
    {
        TempFile file("vmdk-gd", ".vmdk");
        img_instance io{};

        check(create_valid_image(file.text()), "vmdk creates image for GD corruption tests");
        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
            "vmdk baseline GD open");
        img_instance_close(&io);
        const std::uint64_t gd_entry = 26U * kSector;
        const std::uint64_t rgd_entry = 21U * kSector;

        check(patch_u32(file.text(), gd_entry, 0U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects zero primary GD entry");
        check(patch_u32(file.text(), gd_entry, 1U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects GT overlapping descriptor");
        check(patch_u32(file.text(), gd_entry, 26U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects GT overlapping GD");
        check(patch_u32(file.text(), gd_entry, 128U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects GT in grain area");
        check(patch_u32(file.text(), gd_entry, 100000U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects out-of-range GD entry");
        check(patch_u32(file.text(), gd_entry, 27U) &&
                  patch_u32(file.text(), rgd_entry, 0U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects zero redundant GD entry");
        check(patch_u32(file.text(), rgd_entry, 22U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
            "vmdk restores valid GD entries");
        img_instance_close(&io);
    }
    {
        TempFile file("vmdk-gd-duplicate", ".vmdk");
        img_instance io{};
        constexpr std::uint64_t kSize = 64ULL * 1024ULL * 1024ULL;

        check(open_vmdk(file.text(), IMG_OPEN_FLAG_MUST_CREATE, kSize, &io) == IMG_STATUS_OK,
            "vmdk creates 64 MiB image for GD duplicate test");
        img_instance_close(&io);
        check(patch_u32(file.text(), 30U * kSector, 31U) &&
                  patch_u32(file.text(), 30U * kSector + 4U, 31U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects duplicate GD GT entries");
    }
    {
        TempFile file("vmdk-gte", ".vmdk");
        img_instance io{};
        const std::vector<std::uint8_t> data(kGrainBytes, 0x22U);
        const std::uint64_t primary_gte = 27U * kSector;
        const std::uint64_t redundant_gte = 22U * kSector;

        check(create_valid_image(file.text()), "vmdk creates image for GTE corruption tests");
        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
            "vmdk opens for GTE corruption test");
        check(write_bytes(&io, 0U, data.data(), data.size()), "vmdk writes grain 0");
        check(write_bytes(&io, kGrainBytes, data.data(), data.size()), "vmdk writes grain 1");
        img_instance_close(&io);
        check(read_u32_file(file.text(), primary_gte) == 128U, "vmdk grain 0 GTE");
        check(read_u32_file(file.text(), primary_gte + 4U) == 256U, "vmdk grain 1 GTE");
        check(read_u32_file(file.text(), redundant_gte) == 128U, "vmdk redundant grain 0 GTE");
        check(read_u32_file(file.text(), redundant_gte + 4U) == 256U, "vmdk redundant grain 1 GTE");

        check(patch_u32(file.text(), primary_gte, 1U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects GTE=1 without zeroed grain");
        check(patch_u32(file.text(), primary_gte, 129U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects unaligned GTE");
        check(patch_u32(file.text(), primary_gte, 64U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects GTE pointing into metadata");
        check(patch_u32(file.text(), primary_gte, 100000U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects out-of-range GTE");
        check(patch_u32(file.text(), primary_gte, 128U) &&
                  patch_u32(file.text(), primary_gte + 4U, 128U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects duplicate GTE");
        check(patch_u32(file.text(), primary_gte + 4U, 256U) &&
                  patch_u32(file.text(), primary_gte, 0U) &&
                  patch_u32(file.text(), redundant_gte + 4U, 256U) &&
                  patch_u32(file.text(), redundant_gte, 0U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
            "vmdk accepts GTE=0 as unallocated");
        check(all_equal(read_bytes(&io, 0U, 4096U), 0U), "vmdk GTE=0 reads zero");
        img_instance_close(&io);
        check(patch_u32(file.text(), primary_gte, 128U) &&
                  patch_u32(file.text(), primary_gte + 100U * 4U, 128U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects non-zero GTE past logical grain count");
    }
}

img_status open_vmdk_options(
    const std::string& path,
    std::uint32_t flags,
    std::uint32_t subformat,
    std::uint64_t create_size,
    std::uint64_t split_size,
    img_instance* io)
{
    vmdk_open_options options{};

    options.subformat = subformat;
    options.create_size_bytes = create_size;
    options.split_size_bytes = split_size;
    return vmdk_open_with_options(path.c_str(), flags, &options, io);
}

img_status open_vmdk_options_sector(
    const std::string& path,
    std::uint32_t flags,
    std::uint32_t subformat,
    std::uint64_t create_size,
    std::uint32_t sector_size,
    img_instance* io)
{
    vmdk_open_options options{};

    options.subformat = subformat;
    options.sector_size = sector_size;
    options.create_size_bytes = create_size;
    return vmdk_open_with_options(path.c_str(), flags, &options, io);
}

bool write_text_file(const std::string& path, const std::string& text)
{
    std::ofstream stream(path, std::ios::binary);

    stream.write(text.data(), static_cast<std::streamsize>(text.size()));
    stream.close();
    return stream.good();
}

bool write_binary_file(const std::string& path, const std::vector<std::uint8_t>& data)
{
    std::ofstream stream(path, std::ios::binary);

    stream.write(
        reinterpret_cast<const char*>(data.data()),
        static_cast<std::streamsize>(data.size()));
    stream.close();
    return stream.good();
}

std::string standalone_descriptor(
    const std::string& create_type,
    const std::string& extent_lines,
    const std::string& extra_lines = {})
{
    return "# Disk DescriptorFile\n"
           "version=1\n"
           "CID=12345678\n"
           "parentCID=ffffffff\n"
           "createType=\"" + create_type + "\"\n"
           "encoding=\"UTF-8\"\n" +
           extra_lines +
           "\n# Extent description\n" +
           extent_lines +
           "\n# The Disk Data Base\n"
           "ddb.adapterType = \"ide\"\n"
           "ddb.virtualHWVersion = \"4\"\n"
           "ddb.uuid.image = \"01234567-89ab-cdef-0123-456789abcdef\"\n"
           "ddb.uuid.parent = \"00000000-0000-0000-0000-000000000000\"\n";
}

bool snapshot_directory(
    const std::filesystem::path& directory,
    std::map<std::string, std::vector<std::uint8_t>>* snapshot)
{
    snapshot->clear();
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        std::vector<std::uint8_t> data;

        if (!read_file_all(entry.path().string(), &data)) {
            return false;
        }
        (*snapshot)[entry.path().filename().string()] = std::move(data);
    }
    return true;
}

void test_monolithic_flat()
{
    constexpr std::uint64_t kFlatSize = 512ULL * 1024ULL;
    {
        TempDir dir("vmdk-flat");
        const std::string main = (dir.path() / "disk.vmdk").string();
        const std::string flat = (dir.path() / "disk-flat.vmdk").string();
        const std::string descriptor_path = main;
        std::vector<std::uint8_t> pattern(100U);
        img_instance io{};
        vmdk_file_info info{};

        for (std::size_t i = 0U; i < pattern.size(); ++i) {
            pattern[i] = static_cast<std::uint8_t>(0x50U + (i % 11U));
        }

        check(open_vmdk_options(
                  main,
                  IMG_OPEN_FLAG_MUST_CREATE,
                  VMDK_SUBFORMAT_MONOLITHIC_FLAT,
                  kFlatSize,
                  0U,
                  &io) == IMG_STATUS_OK,
            "vmdk creates monolithicFlat");
        check(io.io.size_bytes == kFlatSize, "vmdk monolithicFlat size_bytes");
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK,
            "vmdk monolithicFlat info");
        check(std::strcmp(info.create_type, "monolithicFlat") == 0,
            "vmdk monolithicFlat createType info");
        check(info.extent_count == 1U, "vmdk monolithicFlat extent count");
        check(info.capacity_sectors == 1024U, "vmdk monolithicFlat capacity sectors");
        check(info.grain_size_sectors == 0U, "vmdk monolithicFlat has no grain size");
        check(info.host_size_bytes == kFlatSize, "vmdk monolithicFlat host size");
        check(info.cid != VMDK_CID_NO_PARENT, "vmdk monolithicFlat CID");
        check(info.parent_cid == VMDK_CID_NO_PARENT,
            "vmdk monolithicFlat parentCID");

        const std::string descriptor = read_text_file(descriptor_path);
        check(descriptor.find("createType=\"monolithicFlat\"") != std::string::npos,
            "vmdk monolithicFlat descriptor createType");
        check(descriptor.find("RW 1024 FLAT \"disk-flat.vmdk\" 0") != std::string::npos,
            "vmdk monolithicFlat descriptor extent line");
        check(descriptor.find("parentCID=ffffffff") != std::string::npos,
            "vmdk monolithicFlat descriptor parentCID");
        check(descriptor.find("ddb.adapterType = \"ide\"") != std::string::npos,
            "vmdk monolithicFlat descriptor DDB");
        check(std::filesystem::exists(flat), "vmdk monolithicFlat creates flat extent");
        check(file_size_of(flat) == kFlatSize, "vmdk monolithicFlat flat file size");
        {
            std::vector<std::uint8_t> flat_data;

            check(read_file_all(flat, &flat_data) && all_equal(flat_data, 0U),
                "vmdk monolithicFlat flat file initially zero");
        }
        check(all_equal(read_bytes(&io, 0U, 4096U), 0U),
            "vmdk monolithicFlat initial read is zero");
        check(write_bytes(&io, 1000U, pattern.data(), pattern.size()),
            "vmdk monolithicFlat partial write");
        {
            const std::vector<std::uint8_t> data = read_bytes(&io, 0U, 2048U);

            check(std::all_of(data.begin(), data.begin() + 1000,
                      [](std::uint8_t b) { return b == 0U; }),
                "vmdk monolithicFlat partial write zero head");
            check(std::equal(pattern.begin(), pattern.end(), data.begin() + 1000),
                "vmdk monolithicFlat partial write matches");
            check(std::all_of(data.begin() + 1100, data.end(),
                      [](std::uint8_t b) { return b == 0U; }),
                "vmdk monolithicFlat partial write zero tail");
        }
        {
            std::uint8_t physical[100] = { 0U };

            check(read_file_at(flat, 1000U, physical, sizeof(physical)) &&
                      std::equal(pattern.begin(), pattern.end(), physical),
                "vmdk monolithicFlat flat extent physical offset");
        }
        check(byteio_fill_range(&io.io, 200000U, 70000U, 0x5aU) == BYTEIO_STATUS_OK,
            "vmdk monolithicFlat fill_range");
        check(all_equal(read_bytes(&io, 200000U, 70000U), 0x5aU),
            "vmdk monolithicFlat fill_range data");
        check(all_equal(read_bytes(&io, 199000U, 1000U), 0U) &&
                  all_equal(read_bytes(&io, 270000U, 1000U), 0U),
            "vmdk monolithicFlat fill boundaries");
        check(file_size_of(flat) == kFlatSize, "vmdk monolithicFlat fill keeps size");
        check(byteio_write_at(&io.io, kFlatSize, pattern.data(), 1U) == BYTEIO_STATUS_OUT_OF_RANGE,
            "vmdk monolithicFlat write past end rejected");
        check(byteio_read_at(&io.io, kFlatSize - 1U, pattern.data(), 2U) == BYTEIO_STATUS_OUT_OF_RANGE,
            "vmdk monolithicFlat read past end rejected");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk monolithicFlat flush");
        img_instance_close(&io);

        check(open_vmdk(main, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
            "vmdk monolithicFlat reopened by public open");
        check(io.io.size_bytes == kFlatSize, "vmdk monolithicFlat reopened size");
        check(read_bytes(&io, 1000U, pattern.size()) == pattern,
            "vmdk monolithicFlat reopened pattern");
        check(all_equal(read_bytes(&io, 200000U, 70000U), 0x5aU),
            "vmdk monolithicFlat reopened fill");
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  std::strcmp(info.create_type, "monolithicflat") == 0,
            "vmdk monolithicFlat reopened info createType");
        img_instance_close(&io);

        check(open_vmdk_options(
                  main,
                  IMG_OPEN_FLAG_ALLOW_CREATE,
                  VMDK_SUBFORMAT_MONOLITHIC_FLAT,
                  0U,
                  0U,
                  &io) == IMG_STATUS_OK,
            "vmdk monolithicFlat ALLOW_CREATE existing ignores create size");
        img_instance_close(&io);

        {
            std::map<std::string, std::vector<std::uint8_t>> before;
            std::map<std::string, std::vector<std::uint8_t>> after;

            check(snapshot_directory(dir.path(), &before),
                "vmdk monolithicFlat snapshot before read-only");
            check(open_vmdk(
                      main,
                      IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY,
                      0U,
                      &io) == IMG_STATUS_OK,
                "vmdk monolithicFlat opens read-only");
            check(read_bytes(&io, 1000U, pattern.size()) == pattern,
                "vmdk monolithicFlat read-only reads");
            check(byteio_write_at(&io.io, 0U, pattern.data(), pattern.size()) == BYTEIO_STATUS_READ_ONLY,
                "vmdk monolithicFlat read-only rejects write");
            check(byteio_fill_range(&io.io, 0U, 10U, 0U) == BYTEIO_STATUS_READ_ONLY,
                "vmdk monolithicFlat read-only rejects fill");
            check(img_instance_resize(&io, kFlatSize) == IMG_STATUS_UNSUPPORTED,
                "vmdk monolithicFlat read-only rejects resize");
            check(byteio_flush(&io.io) == BYTEIO_STATUS_OK,
                "vmdk monolithicFlat read-only flush");
            img_instance_close(&io);
            check(snapshot_directory(dir.path(), &after) && before == after,
                "vmdk monolithicFlat read-only leaves files unchanged");
        }
    }

    {
        TempDir dir("vmdk-flat-precheck");
        const std::string main = (dir.path() / "disk.vmdk").string();
        const std::string flat = (dir.path() / "disk-flat.vmdk").string();
        img_instance io{};

        check(write_text_file(flat, "keep"), "vmdk flat orphan extent setup");
        check(open_vmdk_options(
                  main,
                  IMG_OPEN_FLAG_MUST_CREATE,
                  VMDK_SUBFORMAT_MONOLITHIC_FLAT,
                  4096U,
                  0U,
                  &io) == IMG_STATUS_ALREADY_EXISTS,
            "vmdk monolithicFlat MUST_CREATE rejects existing orphan extent");
        check(!std::filesystem::exists(main) && read_text_file(flat) == "keep",
            "vmdk monolithicFlat MUST_CREATE leaves orphan untouched");
        check(open_vmdk_options(
                  main,
                  IMG_OPEN_FLAG_ALLOW_CREATE,
                  VMDK_SUBFORMAT_MONOLITHIC_FLAT,
                  4096U,
                  0U,
                  &io) == IMG_STATUS_ALREADY_EXISTS,
            "vmdk monolithicFlat ALLOW_CREATE rejects existing orphan extent");
        check(!std::filesystem::exists(main) && read_text_file(flat) == "keep",
            "vmdk monolithicFlat ALLOW_CREATE leaves orphan untouched");

        check(make_empty_file(main), "vmdk flat pre-existing empty main setup");
        check(open_vmdk_options(
                  main,
                  IMG_OPEN_FLAG_ALLOW_CREATE,
                  VMDK_SUBFORMAT_MONOLITHIC_FLAT,
                  4096U,
                  0U,
                  &io) == IMG_STATUS_ALREADY_EXISTS,
            "vmdk monolithicFlat ALLOW_CREATE empty main plus orphan rejected");
        check(std::filesystem::exists(main) && file_size_of(main) == 0U &&
                  read_text_file(flat) == "keep",
            "vmdk monolithicFlat pre-existing empty main and orphan preserved");
    }

    {
        TempDir dir("vmdk-flat-missing");
        const std::string main = (dir.path() / "disk.vmdk").string();
        const std::string flat = (dir.path() / "disk-flat.vmdk").string();
        img_instance io{};

        check(open_vmdk_options(
                  main,
                  IMG_OPEN_FLAG_MUST_CREATE,
                  VMDK_SUBFORMAT_MONOLITHIC_FLAT,
                  4096U,
                  0U,
                  &io) == IMG_STATUS_OK,
            "vmdk monolithicFlat create for missing extent test");
        img_instance_close(&io);
        remove_quiet(flat);
        check(open_vmdk(main, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                  IMG_STATUS_NOT_FOUND,
            "vmdk monolithicFlat missing extent returns NOT_FOUND");
    }

    {
        TempDir dir("vmdk-flat-short");
        const std::string main = (dir.path() / "small.vmdk").string();
        const std::string flat = (dir.path() / "small-flat.vmdk").string();
        img_instance io{};

        check(write_binary_file(flat, std::vector<std::uint8_t>(1024U, 0xaaU)),
            "vmdk flat short extent setup");
        check(write_text_file(
                  main,
                  standalone_descriptor(
                      "monolithicFlat",
                      "RW 8 FLAT \"small-flat.vmdk\" 0\n")),
            "vmdk flat short descriptor setup");
        check(open_vmdk(main, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                  IMG_STATUS_LAYOUT_ERROR,
            "vmdk monolithicFlat rejects short flat extent");
    }

    {
        TempDir dir("vmdk-flat-offset");
        const std::string main = (dir.path() / "off.vmdk").string();
        const std::string flat = (dir.path() / "off-flat.vmdk").string();
        img_instance io{};

        check(write_binary_file(
                  flat,
                  std::vector<std::uint8_t>(6U * kSector, 0xaaU)),
            "vmdk flat offset extent setup");
        check(write_text_file(
                  main,
                  standalone_descriptor(
                      "monolithicFlat",
                      "RW 4 FLAT \"off-flat.vmdk\" 2\n")),
            "vmdk flat offset descriptor setup");
        check(open_vmdk(main, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                  IMG_STATUS_OK,
            "vmdk monolithicFlat opens with extent offset");
        check(io.io.size_bytes == 4U * kSector, "vmdk flat offset logical size");
        check(all_equal(read_bytes(&io, 0U, 4U * kSector), 0xaaU),
            "vmdk flat offset reads from physical offset");
        {
            const std::vector<std::uint8_t> data(64U, 0x33U);

            check(write_bytes(&io, 0U, data.data(), data.size()),
                "vmdk flat offset write");
            check(byteio_flush(&io.io) == BYTEIO_STATUS_OK,
                "vmdk flat offset flush");
        }
        {
            std::uint8_t physical[64] = { 0U };
            std::uint8_t prefix[64] = { 0U };

            check(read_file_at(flat, 2U * kSector, physical, sizeof(physical)),
                "vmdk flat offset physical read");
            check(all_equal(
                      std::vector<std::uint8_t>(physical, physical + 64U),
                      0x33U),
                "vmdk flat offset write lands at physical offset");
            check(read_file_at(flat, 0U, prefix, sizeof(prefix)) &&
                      all_equal(
                          std::vector<std::uint8_t>(prefix, prefix + 64U),
                          0xaaU),
                "vmdk flat offset leaves file head unchanged");
        }
        img_instance_close(&io);
    }
}

std::string expect_split_sparse_create(
    const std::filesystem::path& dir,
    const std::string& stem,
    std::uint64_t size,
    std::uint64_t split_size,
    img_instance* io)
{
    const std::string main = (dir / (stem + ".vmdk")).string();

    check(open_vmdk_options(
              main,
              IMG_OPEN_FLAG_MUST_CREATE,
              VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_SPARSE,
              size,
              split_size,
              io) == IMG_STATUS_OK,
        "vmdk creates twoGbMaxExtentSparse " + stem);
    return main;
}

void test_split_sparse()
{
    constexpr std::uint64_t kSplit = 1ULL * 1024ULL * 1024ULL;
    constexpr std::uint64_t kSize = 2560ULL * 1024ULL; /* 2.5 MiB */
    {
        TempDir dir("vmdk-split-sparse");
        img_instance io{};
        vmdk_file_info info{};
        const std::string main = expect_split_sparse_create(
            dir.path(), "split", kSize, kSplit, &io);
        const std::string s001 = (dir.path() / "split-s001.vmdk").string();
        const std::string s002 = (dir.path() / "split-s002.vmdk").string();
        const std::string s003 = (dir.path() / "split-s003.vmdk").string();
        std::vector<std::uint8_t> cross(1024U);
        std::vector<std::uint8_t> tail(4096U);

        for (std::size_t i = 0U; i < cross.size(); ++i) {
            cross[i] = static_cast<std::uint8_t>((i * 5U + 1U) & 0xffU);
        }
        for (std::size_t i = 0U; i < tail.size(); ++i) {
            tail[i] = static_cast<std::uint8_t>((i * 7U + 3U) & 0xffU);
        }

        check(io.io.size_bytes == kSize, "vmdk split sparse size_bytes");
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK,
            "vmdk split sparse info");
        check(std::strcmp(info.create_type, "twoGbMaxExtentSparse") == 0,
            "vmdk split sparse createType info");
        check(info.extent_count == 3U, "vmdk split sparse extent count");
        check(info.capacity_sectors == 5120U, "vmdk split sparse capacity");
        check(info.grain_size_sectors == 128U && info.num_gtes_per_gt == 512U,
            "vmdk split sparse grain defaults");
        check(info.sparse_version == 1U && info.sparse_flags == 3U,
            "vmdk split sparse header version and flags");
        check(info.grain_count == 40U && info.gt_count == 3U,
            "vmdk split sparse aggregate grain metadata");
        check(info.allocated_grains == 0U, "vmdk split sparse initially empty");

        const std::string descriptor = read_text_file(main);
        check(descriptor.find("createType=\"twoGbMaxExtentSparse\"") !=
                  std::string::npos,
            "vmdk split sparse descriptor createType");
        check(descriptor.find("RW 2048 SPARSE \"split-s001.vmdk\"") !=
                  std::string::npos,
            "vmdk split sparse descriptor extent 1");
        check(descriptor.find("RW 2048 SPARSE \"split-s002.vmdk\"") !=
                  std::string::npos,
            "vmdk split sparse descriptor extent 2");
        check(descriptor.find("RW 1024 SPARSE \"split-s003.vmdk\"") !=
                  std::string::npos,
            "vmdk split sparse descriptor extent 3");

        const std::array<std::string, 3> extents = { s001, s002, s003 };
        const std::array<std::uint64_t, 3> capacities = { 2048U, 2048U, 1024U };

        for (std::size_t i = 0U; i < extents.size(); ++i) {
            unsigned char magic[4] = { 0U, 0U, 0U, 0U };

            check(std::filesystem::exists(extents[i]),
                "vmdk split sparse extent exists");
            check(file_size_of(extents[i]) == 64U * 1024U,
                "vmdk split sparse extent initial metadata size");
            check(read_file_at(extents[i], 0U, magic, sizeof(magic)) &&
                      std::memcmp(magic, "KDMV", 4U) == 0,
                "vmdk split sparse extent magic");
            check(read_u64_file(extents[i], VMDK_HEADER_OFFSET_CAPACITY) ==
                      capacities[i],
                "vmdk split sparse extent header capacity");
            check(read_u64_file(extents[i], VMDK_HEADER_OFFSET_DESCRIPTOR_OFFSET) ==
                      0U,
                "vmdk split sparse extent descriptorOffset is 0");
            check(read_u64_file(extents[i], VMDK_HEADER_OFFSET_DESCRIPTOR_SIZE) ==
                      0U,
                "vmdk split sparse extent descriptorSize is 0");
        }

        check(all_equal(read_bytes(&io, 0U, 4096U), 0U),
            "vmdk split sparse initial read zero head");
        check(all_equal(read_bytes(&io, kSplit - 512U, 1024U), 0U),
            "vmdk split sparse initial read zero across extent boundary");

        check(write_bytes(&io, kSplit - 512U, cross.data(), cross.size()),
            "vmdk split sparse write across extent boundary");
        check(read_bytes(&io, kSplit - 512U, cross.size()) == cross,
            "vmdk split sparse cross-boundary readback");
        check(all_equal(read_bytes(&io, kSplit - 1024U, 512U), 0U) &&
                  all_equal(read_bytes(&io, kSplit + 512U, 512U), 0U),
            "vmdk split sparse cross-boundary neighbors zero");
        check(file_size_of(s001) == 128U * 1024U &&
                  file_size_of(s002) == 128U * 1024U &&
                  file_size_of(s003) == 64U * 1024U,
            "vmdk split sparse allocates grains only in touched extents");
        {
            std::uint8_t raw[512] = { 0U };

            check(read_file_at(s001, 130560U, raw, sizeof(raw)) &&
                      std::equal(
                          cross.begin(),
                          cross.begin() + 512,
                          raw),
                "vmdk split sparse first boundary bytes in extent 1");
            check(read_file_at(s002, 65536U, raw, sizeof(raw)) &&
                      std::equal(
                          cross.begin() + 512,
                          cross.end(),
                          raw),
                "vmdk split sparse second boundary bytes in extent 2");
        }

        check(byteio_fill_range(&io.io, kSplit - 50U, 100U, 0xeeU) == BYTEIO_STATUS_OK,
            "vmdk split sparse fill across extent boundary");
        check(all_equal(read_bytes(&io, kSplit - 50U, 100U), 0xeeU),
            "vmdk split sparse boundary fill readback");
        check(write_bytes(&io, 2ULL * kSplit + 100U, tail.data(), tail.size()),
            "vmdk split sparse write into third extent");
        check(read_bytes(&io, 2ULL * kSplit + 100U, tail.size()) == tail,
            "vmdk split sparse third extent readback");
        check(all_equal(read_bytes(&io, 2ULL * kSplit, 100U), 0U),
            "vmdk split sparse third extent head zero");
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK,
            "vmdk split sparse info after writes");
        check(info.allocated_grains == 3U, "vmdk split sparse allocated grains");
        check(info.host_size_bytes == 384U * 1024U,
            "vmdk split sparse host size aggregate");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk split sparse flush");
        img_instance_close(&io);

        check(open_vmdk(main, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                  IMG_STATUS_OK,
            "vmdk split sparse public reopen");
        check(io.io.size_bytes == kSize, "vmdk split sparse reopened size");
        std::vector<std::uint8_t> expected_boundary = cross;

        std::fill(
            expected_boundary.begin() + 462,
            expected_boundary.begin() + 562,
            static_cast<std::uint8_t>(0xeeU));
        check(read_bytes(&io, kSplit - 512U, cross.size()) == expected_boundary,
            "vmdk split sparse reopened boundary pattern");
        {
            const std::vector<std::uint8_t> fill = read_bytes(&io, kSplit - 50U, 100U);

            check(fill.size() == 100U && all_equal(fill, 0xeeU),
                "vmdk split sparse reopened fill merged with write");
        }
        check(read_bytes(&io, 2ULL * kSplit + 100U, tail.size()) == tail,
            "vmdk split sparse reopened third extent");
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.allocated_grains == 3U &&
                  std::strcmp(info.create_type, "twogbmaxextentsparse") == 0,
            "vmdk split sparse reopened info");
        img_instance_close(&io);

        {
            std::map<std::string, std::vector<std::uint8_t>> before;
            std::map<std::string, std::vector<std::uint8_t>> after;

            check(snapshot_directory(dir.path(), &before),
                "vmdk split sparse snapshot before read-only");
            check(open_vmdk(
                      main,
                      IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY,
                      0U,
                      &io) == IMG_STATUS_OK,
                "vmdk split sparse opens read-only");
            {
                std::vector<std::uint8_t> expected_readonly = cross;

                std::fill(
                    expected_readonly.begin() + 462,
                    expected_readonly.begin() + 562,
                    static_cast<std::uint8_t>(0xeeU));
                check(read_bytes(&io, kSplit - 512U, cross.size()) == expected_readonly,
                    "vmdk split sparse read-only reads across extents");
            }
            check(byteio_write_at(&io.io, 0U, cross.data(), 16U) == BYTEIO_STATUS_READ_ONLY,
                "vmdk split sparse read-only rejects write");
            check(byteio_fill_range(&io.io, 0U, 16U, 0U) == BYTEIO_STATUS_READ_ONLY,
                "vmdk split sparse read-only rejects fill");
            check(byteio_flush(&io.io) == BYTEIO_STATUS_OK,
                "vmdk split sparse read-only flush");
            img_instance_close(&io);
            check(snapshot_directory(dir.path(), &after) && before == after,
                "vmdk split sparse read-only leaves files unchanged");
        }
    }

    {
        TempDir dir("vmdk-split-sparse-missing");
        img_instance io{};

        (void)expect_split_sparse_create(dir.path(), "split", 2ULL * kSplit, kSplit, &io);
        img_instance_close(&io);
        remove_quiet(dir.path() / "split-s002.vmdk");
        check(open_vmdk(
                  (dir.path() / "split.vmdk").string(),
                  IMG_OPEN_FLAG_OPEN_EXISTING,
                  0U,
                  &io) == IMG_STATUS_NOT_FOUND,
            "vmdk split sparse missing extent returns NOT_FOUND");
    }

    {
        TempDir dir("vmdk-split-sparse-bad-capacity");
        img_instance io{};

        (void)expect_split_sparse_create(dir.path(), "split", 2ULL * kSplit, kSplit, &io);
        img_instance_close(&io);
        check(patch_u64(
                  (dir.path() / "split-s002.vmdk").string(),
                  VMDK_HEADER_OFFSET_CAPACITY,
                  2047U),
            "vmdk split sparse patches second extent capacity");
        check(open_vmdk(
                  (dir.path() / "split.vmdk").string(),
                  IMG_OPEN_FLAG_OPEN_EXISTING,
                  0U,
                  &io) == IMG_STATUS_LAYOUT_ERROR,
            "vmdk split sparse rejects extent capacity mismatch");
    }

    {
        TempDir dir("vmdk-split-sparse-embedded");
        img_instance io{};

        (void)expect_split_sparse_create(dir.path(), "split", 2ULL * kSplit, kSplit, &io);
        img_instance_close(&io);
        check(patch_u64(
                  (dir.path() / "split-s002.vmdk").string(),
                  VMDK_HEADER_OFFSET_DESCRIPTOR_OFFSET,
                  1U) &&
                  patch_u64(
                      (dir.path() / "split-s002.vmdk").string(),
                      VMDK_HEADER_OFFSET_DESCRIPTOR_SIZE,
                      1U),
            "vmdk split sparse patches second extent descriptor fields");
        check(open_vmdk(
                  (dir.path() / "split.vmdk").string(),
                  IMG_OPEN_FLAG_OPEN_EXISTING,
                  0U,
                  &io) == IMG_STATUS_LAYOUT_ERROR,
            "vmdk split sparse rejects overlapping extent descriptor region");
    }

    {
        TempDir dir("vmdk-split-sparse-bad-gd");
        img_instance io{};
        const std::string s002 = (dir.path() / "split-s002.vmdk").string();

        (void)expect_split_sparse_create(dir.path(), "split", 2ULL * kSplit, kSplit, &io);
        img_instance_close(&io);
        check(patch_u32(s002, 6U * kSector, 0U),
            "vmdk split sparse patches second extent GD entry");
        check(open_vmdk(
                  (dir.path() / "split.vmdk").string(),
                  IMG_OPEN_FLAG_OPEN_EXISTING,
                  0U,
                  &io) == IMG_STATUS_LAYOUT_ERROR,
            "vmdk split sparse rejects bad GD in second extent");
    }

    {
        TempDir dir("vmdk-split-sparse-bad-gte");
        img_instance io{};
        const std::string s003 = (dir.path() / "split-s003.vmdk").string();

        (void)expect_split_sparse_create(dir.path(), "split", kSize, kSplit, &io);
        img_instance_close(&io);
        check(patch_u32(s003, 7U * kSector, 1U),
            "vmdk split sparse patches third extent GTE to 1");
        check(open_vmdk(
                  (dir.path() / "split.vmdk").string(),
                  IMG_OPEN_FLAG_OPEN_EXISTING,
                  0U,
                  &io) == IMG_STATUS_LAYOUT_ERROR,
            "vmdk split sparse rejects bad GTE in third extent");
    }

    {
        TempDir dir("vmdk-split-qemu-style");
        img_instance io{};
        vmdk_file_info info{};
        const std::string extent = (dir.path() / "qstyle-s001.vmdk").string();
        const std::string main = (dir.path() / "qstyle.vmdk").string();
        const std::vector<std::uint8_t> data(kGrainBytes, 0x6bU);

        check(open_vmdk(extent, IMG_OPEN_FLAG_MUST_CREATE, 1024ULL * 1024ULL, &io) ==
                  IMG_STATUS_OK,
            "vmdk creates QEMU-style sparse extent file");
        img_instance_close(&io);
        check(write_text_file(
                  main,
                  standalone_descriptor(
                      "twoGbMaxExtentSparse",
                      "RW 2048 SPARSE \"qstyle-s001.vmdk\"\n")),
            "vmdk writes QEMU-style split descriptor");
        check(open_vmdk(main, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                  IMG_STATUS_OK,
            "vmdk opens sparse extent with reserved embedded descriptor region");
        check(io.io.size_bytes == 1024ULL * 1024ULL,
            "vmdk QEMU-style split logical size");
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.extent_count == 1U &&
                  info.descriptor_offset_sectors == 1U &&
                  info.descriptor_size_sectors == 20U,
            "vmdk QEMU-style split header fields");
        check(all_equal(read_bytes(&io, 0U, 4096U), 0U),
            "vmdk QEMU-style split reads zero before write");
        check(write_bytes(&io, kGrainBytes, data.data(), data.size()),
            "vmdk QEMU-style split writes grain after reserved region");
        check(read_bytes(&io, kGrainBytes, data.size()) == data,
            "vmdk QEMU-style split readback");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk QEMU-style split flush");
        img_instance_close(&io);
        check(open_vmdk(main, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                  IMG_STATUS_OK,
            "vmdk QEMU-style split reopens");
        check(read_bytes(&io, kGrainBytes, data.size()) == data,
            "vmdk QEMU-style split reopened data");
        img_instance_close(&io);
    }
}

void test_split_sparse_2047mib()
{
    constexpr std::uint64_t kMiB = 1024ULL * 1024ULL;
    constexpr std::uint64_t kSize = 2048ULL * kMiB;
    {
        TempDir dir("vmdk-split-2047");
        img_instance io{};
        vmdk_file_info info{};
        const std::string main = expect_split_sparse_create(
            dir.path(), "large", kSize, 0U, &io);
        const std::string s001 = (dir.path() / "large-s001.vmdk").string();
        const std::string s002 = (dir.path() / "large-s002.vmdk").string();
        const std::uint64_t boundary = 2047ULL * kMiB;
        std::vector<std::uint8_t> cross(1024U);

        for (std::size_t i = 0U; i < cross.size(); ++i) {
            cross[i] = static_cast<std::uint8_t>((i * 13U + 5U) & 0xffU);
        }

        check(io.io.size_bytes == kSize, "vmdk 2048 MiB split size_bytes");
        const std::string descriptor = read_text_file(main);

        check(descriptor.find("createType=\"twoGbMaxExtentSparse\"") !=
                  std::string::npos,
            "vmdk 2048 MiB split createType");
        check(descriptor.find("RW 4192256 SPARSE \"large-s001.vmdk\"") !=
                  std::string::npos,
            "vmdk 2048 MiB split first extent is 2047 MiB");
        check(descriptor.find("RW 2048 SPARSE \"large-s002.vmdk\"") !=
                  std::string::npos,
            "vmdk 2048 MiB split second extent is remaining 1 MiB");
        check(file_size_of(s001) == 640U * kSector,
            "vmdk 2047 MiB extent metadata file size");
        check(file_size_of(s002) == 64U * 1024U,
            "vmdk 2048 MiB split tail extent metadata file size");
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.extent_count == 2U &&
                  info.capacity_sectors == 4194304U &&
                  info.grain_count == 32768U &&
                  info.gt_count == 65U,
            "vmdk 2048 MiB split info counts");
        check(all_equal(read_bytes(&io, 0U, 4096U), 0U) &&
                  all_equal(read_bytes(&io, boundary - 512U, 1024U), 0U),
            "vmdk 2048 MiB split initial zeros");
        check(write_bytes(&io, boundary - 512U, cross.data(), cross.size()),
            "vmdk 2048 MiB split write across boundary");
        check(read_bytes(&io, boundary - 512U, cross.size()) == cross,
            "vmdk 2048 MiB split readback across boundary");
        check(file_size_of(s001) == 768U * kSector &&
                  file_size_of(s002) == 256U * kSector,
            "vmdk 2048 MiB split grows only touched grains");
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.allocated_grains == 2U,
            "vmdk 2048 MiB split allocated grain count");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk 2048 MiB split flush");
        img_instance_close(&io);

        check(open_vmdk(main, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                  IMG_STATUS_OK,
            "vmdk 2048 MiB split reopens");
        check(io.io.size_bytes == kSize, "vmdk 2048 MiB split reopened size");
        check(read_bytes(&io, boundary - 512U, cross.size()) == cross,
            "vmdk 2048 MiB split reopened boundary data");
        check(all_equal(read_bytes(&io, 0U, 4096U), 0U),
            "vmdk 2048 MiB split reopened unallocated zero");
        img_instance_close(&io);
    }

    {
        TempDir dir("vmdk-extent-2048");
        img_instance io{};
        vmdk_file_info info{};
        const std::string main = (dir.path() / "ext2048.vmdk").string();
        const std::string s001 = (dir.path() / "ext2048-s001.vmdk").string();
        std::vector<std::uint8_t> tail(512U, 0x77U);

        check(open_vmdk_options(
                  main,
                  IMG_OPEN_FLAG_MUST_CREATE,
                  VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_SPARSE,
                  kSize,
                  2048ULL * kMiB,
                  &io) == IMG_STATUS_OK,
            "vmdk creates single 2048 MiB sparse extent");
        const std::string descriptor = read_text_file(main);

        check(descriptor.find("RW 4194304 SPARSE \"ext2048-s001.vmdk\"") !=
                  std::string::npos,
            "vmdk 2048 MiB extent descriptor line");
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.extent_count == 1U && info.capacity_sectors == 4194304U,
            "vmdk 2048 MiB extent info");
        check(file_size_of(s001) == 640U * kSector,
            "vmdk 2048 MiB extent metadata file size");
        check(write_bytes(&io, kSize - 512U, tail.data(), tail.size()),
            "vmdk 2048 MiB extent writes last sector");
        check(read_bytes(&io, kSize - 512U, tail.size()) == tail,
            "vmdk 2048 MiB extent reads last sector");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk 2048 MiB extent flush");
        img_instance_close(&io);
        check(open_vmdk(main, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                  IMG_STATUS_OK,
            "vmdk 2048 MiB extent reopens");
        check(read_bytes(&io, kSize - 512U, tail.size()) == tail,
            "vmdk 2048 MiB extent reopened data");
        img_instance_close(&io);
    }
}

void test_split_flat()
{
    constexpr std::uint64_t kSplit = 512ULL * 1024ULL;
    constexpr std::uint64_t kSize = 1536ULL * 1024ULL;
    {
        TempDir dir("vmdk-split-flat");
        img_instance io{};
        vmdk_file_info info{};
        const std::string main = (dir.path() / "disk.vmdk").string();
        std::vector<std::uint8_t> cross(512U);

        for (std::size_t i = 0U; i < cross.size(); ++i) {
            cross[i] = static_cast<std::uint8_t>((i * 9U + 7U) & 0xffU);
        }

        check(open_vmdk_options(
                  main,
                  IMG_OPEN_FLAG_MUST_CREATE,
                  VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_FLAT,
                  kSize,
                  kSplit,
                  &io) == IMG_STATUS_OK,
            "vmdk creates twoGbMaxExtentFlat");
        check(io.io.size_bytes == kSize, "vmdk split flat size_bytes");
        const std::string descriptor = read_text_file(main);

        check(descriptor.find("createType=\"twoGbMaxExtentFlat\"") !=
                  std::string::npos,
            "vmdk split flat createType");
        check(descriptor.find("RW 1024 FLAT \"disk-f001.vmdk\" 0") !=
                  std::string::npos,
            "vmdk split flat descriptor extent 1");
        check(descriptor.find("RW 1024 FLAT \"disk-f002.vmdk\" 0") !=
                  std::string::npos,
            "vmdk split flat descriptor extent 2");
        check(descriptor.find("RW 1024 FLAT \"disk-f003.vmdk\" 0") !=
                  std::string::npos,
            "vmdk split flat descriptor extent 3");
        for (int i = 1; i <= 3; ++i) {
            const std::string ext = (dir.path() /
                ("disk-f00" + std::to_string(i) + ".vmdk")).string();

            check(std::filesystem::exists(ext), "vmdk split flat extent exists");
            check(file_size_of(ext) == kSplit, "vmdk split flat extent size");
        }
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.extent_count == 3U &&
                  info.capacity_sectors == 3072U &&
                  info.grain_size_sectors == 0U &&
                  info.host_size_bytes == kSize,
            "vmdk split flat info");
        check(all_equal(read_bytes(&io, 0U, 4096U), 0U),
            "vmdk split flat initial zero");
        check(write_bytes(&io, kSplit - 256U, cross.data(), cross.size()),
            "vmdk split flat write across extent boundary");
        check(read_bytes(&io, kSplit - 256U, cross.size()) == cross,
            "vmdk split flat cross-boundary readback");
        check(byteio_fill_range(&io.io, 2ULL * kSplit - 10U, 20U, 0xddU) == BYTEIO_STATUS_OK,
            "vmdk split flat fill across extent boundary");
        check(all_equal(read_bytes(&io, 2ULL * kSplit - 10U, 20U), 0xddU),
            "vmdk split flat fill readback");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk split flat flush");
        img_instance_close(&io);

        check(open_vmdk(main, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                  IMG_STATUS_OK,
            "vmdk split flat reopens");
        check(io.io.size_bytes == kSize, "vmdk split flat reopened size");
        check(read_bytes(&io, kSplit - 256U, cross.size()) == cross,
            "vmdk split flat reopened boundary");
        check(all_equal(read_bytes(&io, 2ULL * kSplit - 10U, 20U), 0xddU),
            "vmdk split flat reopened fill");
        img_instance_close(&io);

        {
            std::map<std::string, std::vector<std::uint8_t>> before;
            std::map<std::string, std::vector<std::uint8_t>> after;

            check(snapshot_directory(dir.path(), &before),
                "vmdk split flat snapshot before read-only");
            check(open_vmdk(
                      main,
                      IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY,
                      0U,
                      &io) == IMG_STATUS_OK,
                "vmdk split flat opens read-only");
            check(read_bytes(&io, kSplit - 256U, cross.size()) == cross,
                "vmdk split flat read-only reads");
            check(byteio_write_at(&io.io, 0U, cross.data(), 16U) == BYTEIO_STATUS_READ_ONLY,
                "vmdk split flat read-only rejects write");
            check(byteio_fill_range(&io.io, 0U, 16U, 0U) == BYTEIO_STATUS_READ_ONLY,
                "vmdk split flat read-only rejects fill");
            img_instance_close(&io);
            check(snapshot_directory(dir.path(), &after) && before == after,
                "vmdk split flat read-only leaves files unchanged");
        }
    }

    {
        TempDir dir("vmdk-split-flat-missing");
        img_instance io{};
        const std::string main = (dir.path() / "disk.vmdk").string();

        check(open_vmdk_options(
                  main,
                  IMG_OPEN_FLAG_MUST_CREATE,
                  VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_FLAT,
                  2ULL * kSplit,
                  kSplit,
                  &io) == IMG_STATUS_OK,
            "vmdk split flat create for missing extent test");
        img_instance_close(&io);
        remove_quiet(dir.path() / "disk-f002.vmdk");
        check(open_vmdk(main, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                  IMG_STATUS_NOT_FOUND,
            "vmdk split flat missing extent returns NOT_FOUND");
    }

    {
        TempDir dir("vmdk-split-flat-orphan");
        img_instance io{};
        const std::string main = (dir.path() / "disk.vmdk").string();
        const std::string orphan = (dir.path() / "disk-f002.vmdk").string();

        check(write_text_file(orphan, "orphan"),
            "vmdk split flat orphan extent setup");
        check(open_vmdk_options(
                  main,
                  IMG_OPEN_FLAG_MUST_CREATE,
                  VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_FLAT,
                  kSize,
                  kSplit,
                  &io) == IMG_STATUS_ALREADY_EXISTS,
            "vmdk split flat MUST_CREATE rejects existing orphan extent");
        check(!std::filesystem::exists(main) &&
                  !std::filesystem::exists(dir.path() / "disk-f001.vmdk") &&
                  !std::filesystem::exists(dir.path() / "disk-f003.vmdk") &&
                  read_text_file(orphan) == "orphan",
            "vmdk split flat orphan rejection cleans only new files");

        remove_quiet(orphan);
        check(open_vmdk_options(
                  main,
                  IMG_OPEN_FLAG_MUST_CREATE,
                  VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_FLAT,
                  kSize,
                  kSplit,
                  &io) == IMG_STATUS_OK,
            "vmdk split flat create after orphan removed");
        img_instance_close(&io);
        check(open_vmdk_options(
                  main,
                  IMG_OPEN_FLAG_MUST_CREATE,
                  VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_FLAT,
                  kSize,
                  kSplit,
                  &io) == IMG_STATUS_ALREADY_EXISTS,
            "vmdk split flat MUST_CREATE on existing descriptor rejected");
    }

    {
        TempDir dir("vmdk-split-sparse-orphan");
        img_instance io{};
        const std::string main = (dir.path() / "disk.vmdk").string();
        const std::string orphan = (dir.path() / "disk-s002.vmdk").string();

        check(write_text_file(orphan, "orphan"),
            "vmdk split sparse orphan extent setup");
        check(open_vmdk_options(
                  main,
                  IMG_OPEN_FLAG_ALLOW_CREATE,
                  VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_SPARSE,
                  kSize,
                  kSplit,
                  &io) == IMG_STATUS_ALREADY_EXISTS,
            "vmdk split sparse ALLOW_CREATE rejects existing orphan extent");
        check(!std::filesystem::exists(main) &&
                  !std::filesystem::exists(dir.path() / "disk-s001.vmdk") &&
                  !std::filesystem::exists(dir.path() / "disk-s003.vmdk") &&
                  read_text_file(orphan) == "orphan",
            "vmdk split sparse orphan rejection preserves pre-existing files");
    }
}

void test_options_validation()
{
    TempDir dir("vmdk-options");
    const std::string main = (dir.path() / "disk.vmdk").string();
    img_instance io{};

    check(open_vmdk_options(
              main,
              IMG_OPEN_FLAG_MUST_CREATE,
              99U,
              4096U,
              0U,
              &io) == IMG_STATUS_INVALID_ARGUMENT,
        "vmdk options invalid subformat rejected");
    check(!std::filesystem::exists(main), "vmdk invalid options leaves no file");
    check(open_vmdk_options(
              main,
              IMG_OPEN_FLAG_MUST_CREATE,
              VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_FLAT,
              4096U,
              100U,
              &io) == IMG_STATUS_INVALID_ARGUMENT,
        "vmdk options unaligned split size rejected");
    check(!std::filesystem::exists(main), "vmdk invalid split leaves no file");
    check(open_vmdk_options_sector(
              main,
              IMG_OPEN_FLAG_MUST_CREATE,
              VMDK_SUBFORMAT_MONOLITHIC_FLAT,
              4096U,
              4096U,
              &io) == IMG_STATUS_UNSUPPORTED,
        "vmdk options non-512 sector size rejected");
    check(!std::filesystem::exists(main), "vmdk invalid sector size leaves no file");
    check(open_vmdk_options(
              main,
              IMG_OPEN_FLAG_MUST_CREATE,
              VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_FLAT,
              513U,
              512U,
              &io) == IMG_STATUS_INVALID_ARGUMENT,
        "vmdk split flat misaligned capacity rejected");
    check(!std::filesystem::exists(main), "vmdk misaligned split leaves no file");
    check(open_vmdk_options(
              main,
              IMG_OPEN_FLAG_MUST_CREATE | IMG_OPEN_FLAG_SAFE_REPAIR,
              VMDK_SUBFORMAT_MONOLITHIC_FLAT,
              4096U,
              0U,
              &io) == IMG_STATUS_UNSUPPORTED,
        "vmdk options SAFE_REPAIR unsupported");
    check(!std::filesystem::exists(main), "vmdk SAFE_REPAIR leaves no file");
}

void test_descriptor_multi_and_security()
{
    {
        vmdk_descriptor parsed{};
        const std::string text =
            "# Disk DescriptorFile\n"
            "version=1\n"
            "CID=11111111\n"
            "parentCID=ffffffff\n"
            "createType=\"twoGbMaxExtentFlat\"\n"
            "RW 1024 FLAT \"disk-f001.vmdk\" 0\n"
            "RDONLY 512 FLAT \"sub/disk-f002.vmdk\"\n"
            "RW 64 FLAT \"disk-f003.vmdk\" 16\n";

        check(vmdk_descriptor_parse(text.c_str(), text.size(), &parsed) ==
                  IMG_STATUS_OK,
            "vmdk descriptor parses multiple extent lines");
        check(parsed.extent_count == 3U &&
                  parsed.extents[0].size_sectors == 1024U &&
                  parsed.extents[1].access == VMDK_ACCESS_RDONLY &&
                  parsed.extents[1].size_sectors == 512U &&
                  std::strcmp(parsed.extents[1].filename, "sub/disk-f002.vmdk") == 0 &&
                  parsed.extents[2].size_sectors == 64U &&
                  parsed.extents[2].has_offset != 0 &&
                  parsed.extents[2].offset_sectors == 16U,
            "vmdk descriptor multi-extent fields parsed");
        {
            const std::string unclosed =
                "version=1\nCID=11111111\nparentCID=ffffffff\n"
                "createType=\"monolithicFlat\"\n"
                "RW 4 FLAT \"ok-flat.vmdk\n";

            check(vmdk_descriptor_parse(unclosed.c_str(), unclosed.size(), &parsed) ==
                      IMG_STATUS_LAYOUT_ERROR,
                "vmdk descriptor rejects unclosed extent quote");
        }
    }

    {
        TempDir dir("vmdk-desc-security");
        const std::filesystem::path root = dir.path();
        const std::string ok_flat = (root / "ok-flat.vmdk").string();
        const std::string case_path = (root / "case.vmdk").string();
        img_instance io{};

        check(write_binary_file(ok_flat, std::vector<std::uint8_t>(4U * kSector, 0xaaU)),
            "vmdk security ok flat setup");

        auto expect_descriptor = [&](const std::string& descriptor,
                                     img_status expected,
                                     const char* what) {
            check(write_text_file(case_path, descriptor),
                std::string("vmdk writes descriptor for ") + what);
            img_status status = open_vmdk(
                case_path,
                IMG_OPEN_FLAG_OPEN_EXISTING,
                0U,
                &io);
            check(status == expected, what);
            if (status == IMG_STATUS_OK) {
                img_instance_close(&io);
            }
        };

        expect_descriptor(
            standalone_descriptor("monolithicFlat", "RW 4 FLAT \"ok-flat.vmdk\" 0\n"),
            IMG_STATUS_OK,
            "vmdk standalone flat descriptor opens");
        {
            const std::string gbk_name_gbk = "\xb2\xe2\xca\xd4-flat.vmdk";
            const std::string gbk_name_utf8 = "\xe6\xb5\x8b\xe8\xaf\x95-flat.vmdk";
            const std::filesystem::path gbk_flat_path =
                root / std::filesystem::u8path(gbk_name_utf8);
            std::ofstream out(gbk_flat_path, std::ios::binary | std::ios::trunc);
            const std::vector<std::uint8_t> data(4U * kSector, 0xbbU);

            out.write(
                reinterpret_cast<const char*>(data.data()),
                static_cast<std::streamsize>(data.size()));
            out.close();
            check(out.good(), "vmdk GBK extent file setup");
            expect_descriptor(
                "# Disk DescriptorFile\n"
                "version=1\n"
                "CID=12345678\n"
                "parentCID=ffffffff\n"
                "createType=\"monolithicFlat\"\n"
                "encoding=\"GBK\"\n"
                "\n# Extent description\n"
                "RW 4 FLAT \"" + gbk_name_gbk + "\" 0\n"
                "\n# The Disk Data Base\n"
                "ddb.adapterType = \"ide\"\n"
                "ddb.virtualHWVersion = \"4\"\n",
                IMG_STATUS_OK,
                "vmdk standalone flat descriptor decodes GBK extent filename");
        }
        expect_descriptor(
            standalone_descriptor("monolithicFlat", "RW 4 FLAT \"nested/../ok-flat.vmdk\" 0\n"),
            IMG_STATUS_OK,
            "vmdk descriptor normalizes interior parent component");
        expect_descriptor(
            standalone_descriptor("2GbMaxExtentFlat", "RW 4 FLAT \"ok-flat.vmdk\" 0\n"),
            IMG_STATUS_OK,
            "vmdk accepts 2GbMaxExtentFlat alias");
        expect_descriptor(
            standalone_descriptor("monolithicFlat", "RW 4 FLAT \"/ok-flat.vmdk\" 0\n"),
            IMG_STATUS_LAYOUT_ERROR,
            "vmdk descriptor rejects absolute path");
        expect_descriptor(
            standalone_descriptor("monolithicFlat", "RW 4 FLAT \"C:\\\\ok-flat.vmdk\" 0\n"),
            IMG_STATUS_LAYOUT_ERROR,
            "vmdk descriptor rejects drive path");
        expect_descriptor(
            standalone_descriptor("monolithicFlat", "RW 4 FLAT \"\\\\\\\\.\\\\PhysicalDrive0\" 0\n"),
            IMG_STATUS_LAYOUT_ERROR,
            "vmdk descriptor rejects device path");
        expect_descriptor(
            standalone_descriptor("monolithicFlat", "RW 4 FLAT \"../ok-flat.vmdk\" 0\n"),
            IMG_STATUS_LAYOUT_ERROR,
            "vmdk descriptor rejects parent escape path");
        expect_descriptor(
            standalone_descriptor("monolithicFlat", "RW 4 FLAT \"sub/../../ok-flat.vmdk\" 0\n"),
            IMG_STATUS_LAYOUT_ERROR,
            "vmdk descriptor rejects nested parent escape path");
        expect_descriptor(
            standalone_descriptor("monolithicFlat", "RW 4 FLAT \"ok-flat.vmdk/\" 0\n"),
            IMG_STATUS_LAYOUT_ERROR,
            "vmdk descriptor rejects trailing separator path");
        expect_descriptor(
            standalone_descriptor("monolithicFlat", "RW 4 FLAT \"CON .vmdk\" 0\n"),
            IMG_STATUS_LAYOUT_ERROR,
            "vmdk descriptor rejects reserved device name with trailing space");
        expect_descriptor(
            standalone_descriptor("monolithicFlat", "RW 4 FLAT \"missing-flat.vmdk\" 0\n"),
            IMG_STATUS_NOT_FOUND,
            "vmdk descriptor missing extent returns NOT_FOUND");
        expect_descriptor(
            standalone_descriptor("twoGbMaxExtentFlat",
                "RW 4 FLAT \"ok-flat.vmdk\" 0\nRW 4 FLAT \"ok-flat.vmdk\" 0\n"),
            IMG_STATUS_LAYOUT_ERROR,
            "vmdk descriptor rejects duplicate extent tuple");
        expect_descriptor(
            standalone_descriptor("twoGbMaxExtentSparse", "RW 4 ZERO \"x.vmdk\"\n"),
            IMG_STATUS_UNSUPPORTED,
            "vmdk descriptor rejects ZERO extent");
        expect_descriptor(
            standalone_descriptor("twoGbMaxExtentSparse", "RW 4 VMFS \"x.vmdk\"\n"),
            IMG_STATUS_UNSUPPORTED,
            "vmdk descriptor rejects VMFS extent");
        expect_descriptor(
            standalone_descriptor("twoGbMaxExtentSparse", "RW 4 VMFSSPARSE \"x.vmdk\"\n"),
            IMG_STATUS_UNSUPPORTED,
            "vmdk descriptor rejects VMFSSPARSE extent");
        expect_descriptor(
            standalone_descriptor("twoGbMaxExtentSparse", "RW 4 SESPARSE \"x.vmdk\"\n"),
            IMG_STATUS_UNSUPPORTED,
            "vmdk descriptor rejects SESPARSE extent");
        expect_descriptor(
            standalone_descriptor("twoGbMaxExtentSparse", "RW 4 FOO \"x.vmdk\"\n"),
            IMG_STATUS_LAYOUT_ERROR,
            "vmdk descriptor rejects unknown extent type");
        expect_descriptor(
            standalone_descriptor("twoGbMaxExtentFlat", "RW 4 SPARSE \"ok-flat.vmdk\"\n"),
            IMG_STATUS_LAYOUT_ERROR,
            "vmdk descriptor rejects sparse extent in flat type");
        expect_descriptor(
            standalone_descriptor("twoGbMaxExtentSparse", "RW 4 FLAT \"ok-flat.vmdk\" 0\n"),
            IMG_STATUS_LAYOUT_ERROR,
            "vmdk descriptor rejects flat extent in sparse type");
        expect_descriptor(
            standalone_descriptor("monolithicFlat", "RDONLY 4 FLAT \"ok-flat.vmdk\" 0\n"),
            IMG_STATUS_UNSUPPORTED,
            "vmdk descriptor rejects RDONLY extent");
        expect_descriptor(
            standalone_descriptor("monolithicFlat", "NOACCESS 4 FLAT \"ok-flat.vmdk\" 0\n"),
            IMG_STATUS_UNSUPPORTED,
            "vmdk descriptor rejects NOACCESS extent");
        {
            const std::string child =
                "# Disk DescriptorFile\n"
                "version=1\n"
                "CID=12345678\n"
                "parentCID=fffffffe\n"
                "createType=\"monolithicFlat\"\n"
                "RW 4 FLAT \"ok-flat.vmdk\" 0\n";
            expect_descriptor(child, IMG_STATUS_NOT_FOUND,
                "vmdk standalone child parentCID without parent reports NOT_FOUND");

            std::string hint =
                "# Disk DescriptorFile\n"
                "version=1\n"
                "CID=12345678\n"
                "parentCID=ffffffff\n"
                "createType=\"monolithicFlat\"\n"
                "parentFileNameHint=\"base.vmdk\"\n"
                "RW 4 FLAT \"ok-flat.vmdk\" 0\n";
            expect_descriptor(hint, IMG_STATUS_NOT_FOUND,
                "vmdk standalone missing parent hint reports NOT_FOUND");

            std::string cbt = standalone_descriptor(
                "monolithicFlat", "RW 4 FLAT \"ok-flat.vmdk\" 0\n",
                "changeTrackPath=\"cbt\"\n");
            expect_descriptor(cbt, IMG_STATUS_UNSUPPORTED,
                "vmdk standalone descriptor rejects changeTrackPath");

            std::string uuid = standalone_descriptor(
                "monolithicFlat", "RW 4 FLAT \"ok-flat.vmdk\" 0\n");
            uuid += "ddb.uuid.parent = \"01234567-89ab-cdef-0123-456789abcdef\"\n";
            expect_descriptor(uuid, IMG_STATUS_LAYOUT_ERROR,
                "vmdk standalone self-referencing DDB UUID parent reports LAYOUT_ERROR");

            std::string version2 = standalone_descriptor(
                "monolithicFlat", "RW 4 FLAT \"ok-flat.vmdk\" 0\n");
            version2.replace(version2.find("version=1"), 9U, "version=2");
            expect_descriptor(version2, IMG_STATUS_UNSUPPORTED,
                "vmdk standalone descriptor rejects version 2");
        }
        for (const char* type : {
                 "streamOptimized", "vmfsSparse", "seSparse", "vmfs",
                 "fullDevice", "bogus", "monolithicSparse" }) {
            expect_descriptor(
                standalone_descriptor(type, "RW 4 FLAT \"ok-flat.vmdk\" 0\n"),
                IMG_STATUS_UNSUPPORTED,
                (std::string("vmdk standalone descriptor rejects createType ") + type).c_str());
        }
        expect_descriptor(
            standalone_descriptor("monolithicFlat",
                "RW 18446744073709551615 FLAT \"ok-flat.vmdk\" 0\n"),
            IMG_STATUS_LAYOUT_ERROR,
            "vmdk descriptor rejects overflowing extent size");
        expect_descriptor(
            standalone_descriptor("monolithicFlat",
                "RW 4 FLAT \"ok-flat.vmdk\n"),
            IMG_STATUS_LAYOUT_ERROR,
            "vmdk descriptor rejects unclosed quote descriptor line");

        {
            const std::filesystem::path sub = root / "sub";

            std::filesystem::create_directories(sub);
            check(write_text_file(
                      (sub / "case.vmdk").string(),
                      standalone_descriptor(
                          "monolithicFlat",
                          "RW 4 FLAT \"../ok-flat.vmdk\" 0\n")),
                "vmdk writes subdirectory escape descriptor");
            check(open_vmdk(
                      (sub / "case.vmdk").string(),
                      IMG_OPEN_FLAG_OPEN_EXISTING,
                      0U,
                      &io) == IMG_STATUS_LAYOUT_ERROR,
                "vmdk descriptor rejects parent escape from subdirectory");
        }
    }

    {
        char exact[4];
        char too_small[3];
        char double_root[3];

        check(vmdk_path_normalize_identity("C:/", exact, sizeof(exact)) ==
                      IMG_STATUS_OK &&
                  std::strcmp(exact, "c:/") == 0,
            "vmdk path normalize drive root fits exact buffer");
        check(vmdk_path_normalize_identity("C:/", too_small, sizeof(too_small)) ==
                  IMG_STATUS_LAYOUT_ERROR,
            "vmdk path normalize rejects insufficient drive-root buffer");
        check(vmdk_path_normalize_identity("//", double_root, sizeof(double_root)) ==
                      IMG_STATUS_OK &&
                  std::strcmp(double_root, "//") == 0,
            "vmdk path normalize double root fits exact buffer");
    }
}

void test_qemu_padded_descriptors()
{
    auto pad_to_qemu_block = [](const std::string& path, char pad_byte) {
        std::string text = read_text_file(path);

        if (text.empty() || text.size() > 10240U) {
            return false;
        }
        while (!text.empty() &&
               ((text.back() == '\n') || (text.back() == '\r'))) {
            text.pop_back();
        }
        if (text.size() > 10240U) {
            return false;
        }
        text.append(10240U - text.size(), pad_byte);
        return write_text_file(path, text);
    };

    {
        TempDir dir("vmdk-qemu-pad-flat");
        const std::string main = (dir.path() / "pad.vmdk").string();
        const std::vector<std::uint8_t> pattern(96U, 0x5cU);
        img_instance io{};

        check(open_vmdk_options(
                  main,
                  IMG_OPEN_FLAG_MUST_CREATE,
                  VMDK_SUBFORMAT_MONOLITHIC_FLAT,
                  4096U,
                  0U,
                  &io) == IMG_STATUS_OK,
            "vmdk creates monolithicFlat for padded descriptor test");
        img_instance_close(&io);
        check(pad_to_qemu_block(main, ' '), "vmdk pads flat descriptor to 10240 bytes");
        check(file_size_of(main) == 10240U,
            "vmdk padded flat descriptor size");
        check(open_vmdk(main, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                  IMG_STATUS_OK,
            "vmdk opens QEMU 5.2 space-padded monolithicFlat descriptor");
        check(io.io.size_bytes == 4096U, "vmdk padded flat logical size");
        check(all_equal(read_bytes(&io, 0U, 4096U), 0U),
            "vmdk padded flat initial zeros");
        check(write_bytes(&io, 128U, pattern.data(), pattern.size()),
            "vmdk padded flat write");
        check(read_bytes(&io, 128U, pattern.size()) == pattern,
            "vmdk padded flat readback");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk padded flat flush");
        img_instance_close(&io);
        check(file_size_of(main) == 10240U,
            "vmdk padded flat descriptor unchanged after open");
        check(open_vmdk(main, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                  IMG_STATUS_OK &&
                  read_bytes(&io, 128U, pattern.size()) == pattern,
            "vmdk padded flat reopens with data");
        img_instance_close(&io);
    }

    {
        TempDir dir("vmdk-qemu-pad-split");
        const std::string main = (dir.path() / "pad.vmdk").string();
        constexpr std::uint64_t kPadSplit = 256ULL * 1024ULL;
        constexpr std::uint64_t kPadSize = 512ULL * 1024ULL;
        const std::vector<std::uint8_t> pattern(128U, 0x7dU);
        img_instance io{};

        check(open_vmdk_options(
                  main,
                  IMG_OPEN_FLAG_MUST_CREATE,
                  VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_SPARSE,
                  kPadSize,
                  kPadSplit,
                  &io) == IMG_STATUS_OK,
            "vmdk creates split sparse for padded descriptor test");
        img_instance_close(&io);
        check(pad_to_qemu_block(main, ' '), "vmdk pads split descriptor to 10240 bytes");
        check(file_size_of(main) == 10240U,
            "vmdk padded split descriptor size");
        check(open_vmdk(main, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                  IMG_STATUS_OK,
            "vmdk opens QEMU 5.2 space-padded twoGbMaxExtentSparse descriptor");
        check(io.io.size_bytes == kPadSize, "vmdk padded split logical size");
        check(write_bytes(&io, kPadSplit - 64U, pattern.data(), pattern.size()),
            "vmdk padded split write across extent boundary");
        check(read_bytes(&io, kPadSplit - 64U, pattern.size()) == pattern,
            "vmdk padded split readback across extent boundary");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk padded split flush");
        img_instance_close(&io);
        check(open_vmdk(main, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                  IMG_STATUS_OK &&
                  read_bytes(&io, kPadSplit - 64U, pattern.size()) == pattern,
            "vmdk padded split reopens with data");
        img_instance_close(&io);
    }

    {
        TempDir dir("vmdk-qemu-nul-flat");
        const std::string main = (dir.path() / "pad.vmdk").string();
        const std::vector<std::uint8_t> pattern(96U, 0x6aU);
        img_instance io{};

        check(open_vmdk_options(
                  main,
                  IMG_OPEN_FLAG_MUST_CREATE,
                  VMDK_SUBFORMAT_MONOLITHIC_FLAT,
                  4096U,
                  0U,
                  &io) == IMG_STATUS_OK,
            "vmdk creates monolithicFlat for NUL-padded descriptor test");
        img_instance_close(&io);
        check(pad_to_qemu_block(main, '\0'),
            "vmdk pads flat descriptor with NUL to 10240 bytes");
        check(file_size_of(main) == 10240U,
            "vmdk NUL-padded flat descriptor size");
        {
            std::uint8_t tail[16];

            std::memset(tail, 0xff, sizeof(tail));
            check(read_file_at(main, 10240U - sizeof(tail), tail, sizeof(tail)) &&
                      all_equal(std::vector<std::uint8_t>(tail, tail + sizeof(tail)), 0U),
                "vmdk NUL-padded flat descriptor tail is zero");
        }
        check(open_vmdk(main, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                  IMG_STATUS_OK,
            "vmdk opens QEMU 5.2 NUL-padded monolithicFlat descriptor");
        check(io.io.size_bytes == 4096U, "vmdk NUL-padded flat logical size");
        check(all_equal(read_bytes(&io, 0U, 4096U), 0U),
            "vmdk NUL-padded flat initial zeros");
        check(write_bytes(&io, 128U, pattern.data(), pattern.size()),
            "vmdk NUL-padded flat write");
        check(read_bytes(&io, 128U, pattern.size()) == pattern,
            "vmdk NUL-padded flat readback");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk NUL-padded flat flush");
        img_instance_close(&io);
        check(open_vmdk(main, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                  IMG_STATUS_OK &&
                  read_bytes(&io, 128U, pattern.size()) == pattern,
            "vmdk NUL-padded flat reopens with data");
        img_instance_close(&io);

        {
            std::string bad = standalone_descriptor(
                "monolithicFlat",
                "RW 8 FLAT \"pad-flat.vmdk\" 0\n");

            while (!bad.empty() &&
                   ((bad.back() == '\n') || (bad.back() == '\r'))) {
                bad.pop_back();
            }
            bad.push_back('\0');
            bad += "junk";
            bad.append(10240U - bad.size(), '\0');
            check(write_text_file(main, bad),
                "vmdk writes internal-NUL descriptor sample");
            check(open_vmdk(main, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
                "vmdk rejects NUL followed by non-zero content in descriptor");
        }
    }

    {
        TempDir dir("vmdk-qemu-nul-split");
        const std::string main = (dir.path() / "pad.vmdk").string();
        constexpr std::uint64_t kPadSplit = 256ULL * 1024ULL;
        constexpr std::uint64_t kPadSize = 512ULL * 1024ULL;
        const std::vector<std::uint8_t> pattern(128U, 0x4bU);
        img_instance io{};

        check(open_vmdk_options(
                  main,
                  IMG_OPEN_FLAG_MUST_CREATE,
                  VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_SPARSE,
                  kPadSize,
                  kPadSplit,
                  &io) == IMG_STATUS_OK,
            "vmdk creates split sparse for NUL-padded descriptor test");
        img_instance_close(&io);
        check(pad_to_qemu_block(main, '\0'),
            "vmdk pads split descriptor with NUL to 10240 bytes");
        check(file_size_of(main) == 10240U,
            "vmdk NUL-padded split descriptor size");
        check(open_vmdk(main, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                  IMG_STATUS_OK,
            "vmdk opens QEMU 5.2 NUL-padded twoGbMaxExtentSparse descriptor");
        check(io.io.size_bytes == kPadSize, "vmdk NUL-padded split logical size");
        check(write_bytes(&io, kPadSplit - 64U, pattern.data(), pattern.size()),
            "vmdk NUL-padded split write across extent boundary");
        check(read_bytes(&io, kPadSplit - 64U, pattern.size()) == pattern,
            "vmdk NUL-padded split readback across extent boundary");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk NUL-padded split flush");
        img_instance_close(&io);
        check(open_vmdk(main, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                  IMG_STATUS_OK &&
                  read_bytes(&io, kPadSplit - 64U, pattern.size()) == pattern,
            "vmdk NUL-padded split reopens with data");
        img_instance_close(&io);
    }

    {
        vmdk_descriptor parsed{};
        std::string padded = standalone_descriptor(
            "monolithicFlat",
            "RW 4 FLAT \"pad-flat.vmdk\" 0\n");

        while (!padded.empty() &&
               ((padded.back() == '\n') || (padded.back() == '\r'))) {
            padded.pop_back();
        }
        padded.append(10240U - padded.size(), ' ');
        check(vmdk_descriptor_parse(padded.c_str(), padded.size(), &parsed) ==
                  IMG_STATUS_OK,
            "vmdk parser accepts trailing whitespace padding without newline");
        {
            std::string nul_padded = standalone_descriptor(
                "monolithicFlat",
                "RW 4 FLAT \"pad-flat.vmdk\" 0\n");

            while (!nul_padded.empty() &&
                   ((nul_padded.back() == '\n') || (nul_padded.back() == '\r'))) {
                nul_padded.pop_back();
            }
            nul_padded.append(10240U - nul_padded.size(), '\0');
            check(vmdk_descriptor_parse(
                      nul_padded.c_str(),
                      nul_padded.size(),
                      &parsed) == IMG_STATUS_OK,
                "vmdk parser accepts trailing NUL padding without newline");
        }
        {
            std::string internal_nul = standalone_descriptor(
                "monolithicFlat",
                "RW 4 FLAT \"pad-flat.vmdk\" 0\n");

            internal_nul.push_back('\0');
            internal_nul += "junk";
            internal_nul.append(10240U - internal_nul.size(), '\0');
            check(vmdk_descriptor_parse(
                      internal_nul.c_str(),
                      internal_nul.size(),
                      &parsed) == IMG_STATUS_LAYOUT_ERROR,
                "vmdk parser rejects NUL followed by non-zero content");
        }
        {
            std::string long_line = standalone_descriptor(
                "monolithicFlat",
                "RW 4 FLAT \"pad-flat.vmdk\" 0\n");

            long_line += "ddb.custom = \"" + std::string(5000U, 'x') + "\"\n";
            check(vmdk_descriptor_parse(
                      long_line.c_str(),
                      long_line.size(),
                      &parsed) == IMG_STATUS_LAYOUT_ERROR,
                "vmdk parser still rejects over-long content line");
        }
        {
            const std::string spaces(10240U, ' ');

            check(vmdk_descriptor_parse(
                      spaces.c_str(),
                      spaces.size(),
                      &parsed) == IMG_STATUS_LAYOUT_ERROR,
                "vmdk parser rejects whitespace-only descriptor");
        }
        {
            const std::string nuls(10240U, '\0');

            check(vmdk_descriptor_parse(
                      nuls.c_str(),
                      nuls.size(),
                      &parsed) == IMG_STATUS_LAYOUT_ERROR,
                "vmdk parser rejects NUL-only descriptor");
        }
    }
}

std::vector<std::uint8_t> make_pattern(std::uint8_t seed, std::size_t length)
{
    std::vector<std::uint8_t> data(length);

    for (std::size_t i = 0U; i < length; ++i) {
        data[i] = static_cast<std::uint8_t>(seed + (i % 17U));
    }
    return data;
}

img_status create_child_image(
    const std::string& path,
    const std::string& parent_path,
    std::uint64_t create_size,
    std::uint32_t link_type,
    img_instance* io)
{
    vmdk_open_options options{};

    options.subformat = VMDK_SUBFORMAT_MONOLITHIC_SPARSE;
    options.create_size_bytes = create_size;
    options.create_parent_path = parent_path.c_str();
    options.create_parent_link_type = link_type;
    return vmdk_open_with_options(
        path.c_str(),
        IMG_OPEN_FLAG_MUST_CREATE,
        &options,
        io);
}

bool parse_disk_descriptor(
    const std::string& path,
    bool embedded,
    vmdk_descriptor* out)
{
    const std::string text = embedded ? read_descriptor_text(path) : read_text_file(path);

    if (text.empty()) {
        return false;
    }
    return vmdk_descriptor_parse(text.c_str(), text.size(), out) == IMG_STATUS_OK;
}

std::string uuid_string(const unsigned char uuid[16])
{
    char text[37];

    vmdk_format_uuid(uuid, text);
    return std::string(text);
}

std::string hex_cid(std::uint32_t cid)
{
    char text[9];

    std::snprintf(text, sizeof(text), "%08x", static_cast<unsigned>(cid));
    return std::string(text);
}

std::string build_descriptor(
    const std::string& create_type,
    const std::string& extent_lines,
    const std::string& cid,
    const std::string& parent_cid,
    const std::string& hint,
    const std::string& ddb_extra,
    bool include_encoding = true)
{
    std::string text = "# Disk DescriptorFile\nversion=1\n";

    if (include_encoding) {
        text += "encoding=\"UTF-8\"\n";
    }
    text += "CID=" + cid + "\n";
    text += "parentCID=" + parent_cid + "\n";
    text += "createType=\"" + create_type + "\"\n";
    if (!hint.empty()) {
        text += "parentFileNameHint=\"" + hint + "\"\n";
    }
    text += "\n# Extent description\n";
    text += extent_lines;
    text += "\n# The Disk Data Base\n#DDB\n\n"
            "ddb.adapterType = \"ide\"\n"
            "ddb.geometry.cylinders = \"2\"\n"
            "ddb.geometry.heads = \"16\"\n"
            "ddb.geometry.sectors = \"63\"\n"
            "ddb.virtualHWVersion = \"4\"\n"
            "ddb.toolsVersion = \"2147483647\"\n";
    text += ddb_extra;
    return text;
}

bool create_monolithic_descriptor_image(
    const std::string& path,
    std::uint64_t size,
    const std::string& descriptor)
{
    img_instance io{};

    if (open_vmdk(path, IMG_OPEN_FLAG_MUST_CREATE, size, &io) != IMG_STATUS_OK) {
        return false;
    }
    img_instance_close(&io);
    return replace_descriptor(path, descriptor);
}

bool verify_snapshot_unchanged(
    const std::filesystem::path& directory,
    const std::map<std::string, std::vector<std::uint8_t>>& snapshot)
{
    for (const auto& item : snapshot) {
        std::vector<std::uint8_t> current;

        if (!read_file_all((directory / item.first).string(), &current) ||
            current != item.second) {
            return false;
        }
    }
    return true;
}

bool apply_write(
    std::vector<std::uint8_t>* expected,
    std::uint64_t offset,
    const std::vector<std::uint8_t>& data)
{
    if ((offset + data.size()) > expected->size()) {
        return false;
    }
    std::copy(
        data.begin(),
        data.end(),
        expected->begin() + static_cast<std::ptrdiff_t>(offset));
    return true;
}

bool apply_fill(
    std::vector<std::uint8_t>* expected,
    std::uint64_t offset,
    std::uint64_t length,
    std::uint8_t value)
{
    if ((offset + length) > expected->size()) {
        return false;
    }
    std::fill(
        expected->begin() + static_cast<std::ptrdiff_t>(offset),
        expected->begin() + static_cast<std::ptrdiff_t>(offset + length),
        value);
    return true;
}

void check_parent_subformat_cow(
    std::uint32_t subformat,
    std::uint64_t split_size,
    const std::string& dir_name,
    const std::string& label)
{
    constexpr std::uint64_t kSize = 1ULL * 1024ULL * 1024ULL;
    TempDir dir(dir_name);
    const std::string base = (dir.path() / "base.vmdk").string();
    const std::string child = (dir.path() / "child.vmdk").string();
    img_instance base_io{};
    img_instance child_io{};
    std::map<std::string, std::vector<std::uint8_t>> snapshot;
    const std::vector<std::uint8_t> pattern = make_pattern(0x20U, static_cast<std::size_t>(kSize));

    check(open_vmdk_options(
              base,
              IMG_OPEN_FLAG_MUST_CREATE,
              subformat,
              kSize,
              split_size,
              &base_io) == IMG_STATUS_OK,
        "vmdk creates " + label + " parent for child COW");
    check(write_bytes(&base_io, 0U, pattern.data(), pattern.size()),
        "vmdk writes " + label + " parent data");
    check(byteio_flush(&base_io.io) == BYTEIO_STATUS_OK,
        "vmdk flushes " + label + " parent");
    img_instance_close(&base_io);
    check(snapshot_directory(dir.path(), &snapshot),
        "vmdk snapshots " + label + " parent files");

    check(create_child_image(child, base, kSize, VMDK_PARENT_LINK_QEMU_VMWARE, &child_io) ==
              IMG_STATUS_OK,
        "vmdk creates child over " + label + " parent");
    check(read_bytes(&child_io, 0U, static_cast<std::size_t>(kSize)) == pattern,
        "vmdk child reads " + label + " parent data");

    std::vector<std::uint8_t> expected = pattern;
    const std::vector<std::uint8_t> patch = make_pattern(0xC0U, 37U);
    const std::vector<std::uint8_t> zeros(static_cast<std::size_t>(kGrainBytes), 0U);

    check(write_bytes(&child_io, 1000U, patch.data(), patch.size()),
        "vmdk child partial write over " + label + " parent");
    check(apply_write(&expected, 1000U, patch),
        "vmdk updates expected bytes for " + label + " partial write");
    check(write_bytes(&child_io, 2U * kGrainBytes, zeros.data(), zeros.size()),
        "vmdk child full zero write over " + label + " parent");
    check(apply_write(&expected, 2U * kGrainBytes, zeros),
        "vmdk updates expected bytes for " + label + " zero write");
    check(read_bytes(&child_io, 0U, static_cast<std::size_t>(kSize)) == expected,
        "vmdk child COW content matches over " + label + " parent");
    check(byteio_flush(&child_io.io) == BYTEIO_STATUS_OK,
        "vmdk flushes child over " + label + " parent");
    img_instance_close(&child_io);
    check(verify_snapshot_unchanged(dir.path(), snapshot),
        "vmdk " + label + " parent files stay unchanged");
}

void test_parent_child_qemu_cow()
{
    constexpr std::uint64_t kSize = 1ULL * 1024ULL * 1024ULL;
    constexpr std::uint64_t kGrain = kGrainBytes;
    TempDir dir("vmdk-child-qemu-cow");
    const std::string base = (dir.path() / "base.vmdk").string();
    const std::string child = (dir.path() / "child.vmdk").string();
    img_instance base_io{};
    img_instance child_io{};
    vmdk_file_info base_info{};
    vmdk_file_info child_info{};
    vmdk_file_info after_info{};
    vmdk_descriptor base_desc{};
    vmdk_descriptor child_desc{};
    std::vector<std::uint8_t> expected(static_cast<std::size_t>(kSize), 0U);
    std::vector<std::uint8_t> base_bytes_before;

    check(open_vmdk(base, IMG_OPEN_FLAG_MUST_CREATE, kSize, &base_io) == IMG_STATUS_OK,
        "vmdk child test creates monolithicSparse base");
    {
        struct BaseFill {
            std::uint64_t grain;
            std::uint8_t seed;
        };
        const BaseFill fills[] = {
            { 0U, 0x11U }, { 1U, 0x22U }, { 4U, 0x44U },
            { 5U, 0x55U }, { 6U, 0x66U }, { 7U, 0x77U }, { 8U, 0x88U }
        };

        for (const BaseFill& item : fills) {
            const std::vector<std::uint8_t> data = make_pattern(item.seed, static_cast<std::size_t>(kGrain));

            check(write_bytes(&base_io, item.grain * kGrain, data.data(), data.size()),
                "vmdk writes base grain pattern");
            check(apply_write(&expected, item.grain * kGrain, data),
                "vmdk applies base grain pattern to expected");
        }
    }
    {
        const std::vector<std::uint8_t> partial = make_pattern(0x33U, 1000U);

        check(write_bytes(&base_io, 3U * kGrain, partial.data(), partial.size()),
            "vmdk writes partial base grain");
        check(apply_write(&expected, 3U * kGrain, partial),
            "vmdk applies partial base grain to expected");
    }
    check(byteio_flush(&base_io.io) == BYTEIO_STATUS_OK, "vmdk flushes base before child");
    check(vmdk_file_get_info(&base_io, &base_info) == IMG_STATUS_OK, "vmdk base info");
    img_instance_close(&base_io);
    check(parse_disk_descriptor(base, true, &base_desc), "vmdk parses base embedded descriptor");
    check(read_file_all(base, &base_bytes_before), "vmdk snapshots base file bytes");

    check(create_child_image(child, base, kSize, VMDK_PARENT_LINK_QEMU_VMWARE, &child_io) ==
              IMG_STATUS_OK,
        "vmdk creates QEMU-style hint+parentCID child");
    check(child_io.io.size_bytes == kSize, "vmdk child size_bytes matches parent");
    check(vmdk_file_get_info(&child_io, &child_info) == IMG_STATUS_OK, "vmdk child info");
    check(child_info.parent_cid == base_info.cid, "vmdk child parentCID equals parent CID");
    check(child_info.cid != base_info.cid && child_info.cid != VMDK_CID_NO_PARENT,
        "vmdk child CID differs from parent");
    const std::uint32_t initial_child_cid = child_info.cid;
    check(parse_disk_descriptor(child, true, &child_desc), "vmdk parses child embedded descriptor");
    check(child_desc.has_parent_file_hint != 0 &&
              std::string(child_desc.parent_file_name_hint) == "base.vmdk",
        "vmdk child descriptor stores relative parentFileNameHint");
    check(child_desc.parent_cid == base_info.cid, "vmdk child descriptor parentCID");
    check(child_desc.ddb.has_uuid_parent != 0 &&
              std::memcmp(child_desc.ddb.uuid_parent, base_desc.ddb.uuid_image, 16U) == 0,
        "vmdk child descriptor parent UUID matches parent image UUID");

    check(read_bytes(&child_io, 0U, static_cast<std::size_t>(kSize)) == expected,
        "vmdk child reads parent data before writes");

    {
        const std::vector<std::uint8_t> patch = make_pattern(0xC5U, 10U);

        check(write_bytes(&child_io, 100U, patch.data(), patch.size()),
            "vmdk child partial write into unallocated parent grain");
        check(apply_write(&expected, 100U, patch),
            "vmdk applies child partial write expected");
        check(read_bytes(&child_io, 0U, static_cast<std::size_t>(kSize)) == expected,
            "vmdk child partial write COW copies rest of parent grain");
        check(vmdk_file_get_info(&child_io, &child_info) == IMG_STATUS_OK &&
                  child_info.cid != initial_child_cid,
            "vmdk child first write updates CID");
        check(parse_disk_descriptor(child, true, &child_desc) &&
                  child_desc.cid == child_info.cid,
            "vmdk child embedded descriptor CID persisted");
        check(child_desc.parent_cid == base_info.cid,
            "vmdk child parentCID unchanged by child CID update");
    }
    {
        const std::vector<std::uint8_t> patch = make_pattern(0xD2U, 5U);

        check(write_bytes(&child_io, 200U, patch.data(), patch.size()),
            "vmdk child second partial write into allocated grain");
        check(apply_write(&expected, 200U, patch),
            "vmdk applies second partial write expected");
        check(read_bytes(&child_io, 0U, static_cast<std::size_t>(kSize)) == expected,
            "vmdk child direct write into allocated grain preserves grain");
    }
    {
        const std::vector<std::uint8_t> full = make_pattern(0x9AU, static_cast<std::size_t>(kGrain));

        check(write_bytes(&child_io, 2U * kGrain, full.data(), full.size()),
            "vmdk child full non-zero write into unallocated grain");
        check(apply_write(&expected, 2U * kGrain, full),
            "vmdk applies full non-zero expected");
        check(read_bytes(&child_io, 2U * kGrain, static_cast<std::size_t>(kGrain)) == full,
            "vmdk child full non-zero write does not fall back to parent");
    }
    {
        const std::vector<std::uint8_t> zeros(static_cast<std::size_t>(kGrain), 0U);

        check(write_bytes(&child_io, 4U * kGrain, zeros.data(), zeros.size()),
            "vmdk child full zero write into unallocated grain");
        check(apply_write(&expected, 4U * kGrain, zeros),
            "vmdk applies full zero expected");
        check(read_bytes(&child_io, 4U * kGrain, static_cast<std::size_t>(kGrain)) == zeros,
            "vmdk child full zero write does not fall back to parent");
        check(byteio_fill_range(&child_io.io, 1U * kGrain, kGrain, 0U) == BYTEIO_STATUS_OK,
            "vmdk child full zero fill on parent grain");
        check(apply_fill(&expected, 1U * kGrain, kGrain, 0U),
            "vmdk applies full zero fill expected");
        check(read_bytes(&child_io, 1U * kGrain, static_cast<std::size_t>(kGrain)) == zeros,
            "vmdk child full zero fill does not fall back to parent");
    }
    {
        const std::uint64_t offset = 5U * kGrain + 100U;

        check(byteio_fill_range(&child_io.io, offset, 512U, 0U) == BYTEIO_STATUS_OK,
            "vmdk child partial zero fill COW");
        check(apply_fill(&expected, offset, 512U, 0U),
            "vmdk applies partial zero fill expected");
        check(read_bytes(&child_io, 0U, static_cast<std::size_t>(kSize)) == expected,
            "vmdk child partial zero fill preserves parent grain remainder");
    }
    {
        const std::uint64_t offset = 6U * kGrain + 1000U;
        const std::uint64_t length = kGrain + 100U;

        check(byteio_fill_range(&child_io.io, offset, length, 0xE7U) == BYTEIO_STATUS_OK,
            "vmdk child cross-grain fill COW");
        check(apply_fill(&expected, offset, length, 0xE7U),
            "vmdk applies cross-grain fill expected");
        check(read_bytes(&child_io, 0U, static_cast<std::size_t>(kSize)) == expected,
            "vmdk child cross-grain fill preserves parent data");
    }
    {
        const std::uint64_t offset = 8U * kGrain + 200U;
        const std::vector<std::uint8_t> zeros(40U, 0U);

        check(write_bytes(&child_io, offset, zeros.data(), zeros.size()),
            "vmdk child partial zero write COW");
        check(apply_write(&expected, offset, zeros),
            "vmdk applies partial zero write expected");
        check(read_bytes(&child_io, 0U, static_cast<std::size_t>(kSize)) == expected,
            "vmdk child partial zero write preserves parent grain remainder");
    }
    check(byteio_flush(&child_io.io) == BYTEIO_STATUS_OK, "vmdk flushes child after COW");
    check(read_bytes(&child_io, 0U, static_cast<std::size_t>(kSize)) == expected,
        "vmdk child full content after COW");
    check(vmdk_file_get_info(&child_io, &after_info) == IMG_STATUS_OK, "vmdk child info after writes");
    img_instance_close(&child_io);

    {
        std::vector<std::uint8_t> base_bytes_after;

        check(read_file_all(base, &base_bytes_after) && base_bytes_after == base_bytes_before,
            "vmdk child writes leave parent file bytes unchanged");
    }
    {
        img_instance verify_io{};
        vmdk_file_info verify_info{};

        check(open_vmdk(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &verify_io) == IMG_STATUS_OK &&
                  read_bytes(&verify_io, 0U, static_cast<std::size_t>(kSize)) == expected,
            "vmdk child reopens with COW content");
        check(vmdk_file_get_info(&verify_io, &verify_info) == IMG_STATUS_OK &&
                  verify_info.cid == after_info.cid,
            "vmdk child CID persists after reopen");
        img_instance_close(&verify_io);
        check(open_vmdk(base, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &verify_io) == IMG_STATUS_OK &&
                  vmdk_file_get_info(&verify_io, &verify_info) == IMG_STATUS_OK &&
                  verify_info.cid == base_info.cid,
            "vmdk parent CID stays unchanged after child writes");
        img_instance_close(&verify_io);
    }

    {
        std::vector<std::uint8_t> child_bytes_before;
        img_instance ro_io{};
        const std::uint8_t byte = 0x5AU;

        check(read_file_all(child, &child_bytes_before), "vmdk snapshots child before RO open");
        check(open_vmdk(
                  child,
                  IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY,
                  0U,
                  &ro_io) == IMG_STATUS_OK,
            "vmdk opens child read-only");
        check(read_bytes(&ro_io, 0U, static_cast<std::size_t>(kSize)) == expected,
            "vmdk read-only child reads COW content");
        check(byteio_write_at(&ro_io.io, 0U, &byte, 1U) == BYTEIO_STATUS_READ_ONLY,
            "vmdk read-only child rejects write");
        check(byteio_fill_range(&ro_io.io, 0U, 512U, 0U) == BYTEIO_STATUS_READ_ONLY,
            "vmdk read-only child rejects fill");
        check(img_instance_resize(&ro_io, kSize * 2U) == IMG_STATUS_UNSUPPORTED,
            "vmdk read-only child rejects resize");
        check(byteio_flush(&ro_io.io) == BYTEIO_STATUS_OK, "vmdk read-only child flush");
        img_instance_close(&ro_io);
        {
            std::vector<std::uint8_t> child_bytes_after;

            check(read_file_all(child, &child_bytes_after) &&
                      child_bytes_after == child_bytes_before,
                "vmdk read-only child leaves child bytes unchanged");
        }
    }

    check_parent_subformat_cow(
        VMDK_SUBFORMAT_MONOLITHIC_FLAT,
        0U,
        "vmdk-child-flat-parent",
        "monolithicFlat");
    check_parent_subformat_cow(
        VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_SPARSE,
        512ULL * 1024ULL,
        "vmdk-child-split-sparse-parent",
        "twoGbMaxExtentSparse");
    check_parent_subformat_cow(
        VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_FLAT,
        512ULL * 1024ULL,
        "vmdk-child-split-flat-parent",
        "twoGbMaxExtentFlat");
}

void test_parent_child_standalone_and_qemu_external()
{
    constexpr std::uint64_t kSize = 1ULL * 1024ULL * 1024ULL;
    constexpr std::uint64_t kSplit = 512ULL * 1024ULL;
    constexpr std::uint64_t kGrain = kGrainBytes;
    TempDir dir("vmdk-child-standalone");
    const std::string base = (dir.path() / "base.vmdk").string();
    const std::string child = (dir.path() / "child.vmdk").string();
    img_instance base_io{};
    img_instance child_io{};
    vmdk_file_info base_info{};
    vmdk_descriptor base_desc{};
    std::map<std::string, std::vector<std::uint8_t>> snapshot;
    std::vector<std::uint8_t> expected = make_pattern(0x30U, static_cast<std::size_t>(kSize));

    check(open_vmdk(base, IMG_OPEN_FLAG_MUST_CREATE, kSize, &base_io) == IMG_STATUS_OK,
        "vmdk standalone child test creates base");
    check(write_bytes(&base_io, 0U, expected.data(), expected.size()),
        "vmdk standalone child test writes base");
    check(byteio_flush(&base_io.io) == BYTEIO_STATUS_OK, "vmdk standalone child test flushes base");
    check(vmdk_file_get_info(&base_io, &base_info) == IMG_STATUS_OK, "vmdk standalone base info");
    img_instance_close(&base_io);
    check(parse_disk_descriptor(base, true, &base_desc), "vmdk parses standalone base descriptor");
    check(snapshot_directory(dir.path(), &snapshot), "vmdk snapshots standalone base");

    check(open_vmdk_options(
              child,
              IMG_OPEN_FLAG_MUST_CREATE,
              VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_SPARSE,
              kSize,
              kSplit,
              &child_io) == IMG_STATUS_OK,
        "vmdk creates split sparse image to use as standalone child");
    img_instance_close(&child_io);

    {
        std::string text = build_descriptor(
            "twoGbMaxExtentSparse",
            "RW 1024 SPARSE \"child-s001.vmdk\"\n"
            "RW 1024 SPARSE \"child-s002.vmdk\"\n",
            "33334444",
            hex_cid(base_info.cid),
            "base.vmdk",
            "ddb.uuid.image = \"aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee\"\n"
            "ddb.uuid.parent = \"" + uuid_string(base_desc.ddb.uuid_image) + "\"\n");

        while (!text.empty() && ((text.back() == '\n') || (text.back() == '\r'))) {
            text.pop_back();
        }
        check(text.size() < 10240U, "vmdk standalone child descriptor fits QEMU block");
        text.append(10240U - text.size(), '\0');
        check(write_text_file(child, text), "vmdk writes QEMU-padded standalone child descriptor");
        check(file_size_of(child) == 10240U, "vmdk standalone child descriptor is 10240 bytes");
    }

    check(open_vmdk(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &child_io) == IMG_STATUS_OK,
        "vmdk opens QEMU 5.2 NUL-padded standalone child descriptor");
    check(child_io.io.size_bytes == kSize, "vmdk standalone child size");
    {
        vmdk_file_info info{};

        check(vmdk_file_get_info(&child_io, &info) == IMG_STATUS_OK &&
                  info.parent_cid == base_info.cid,
            "vmdk standalone child parentCID matches base");
    }
    check(read_bytes(&child_io, 0U, static_cast<std::size_t>(kSize)) == expected,
        "vmdk standalone child reads base data");

    {
        const std::uint64_t offset = kSplit - 100U;
        const std::vector<std::uint8_t> patch = make_pattern(0xB4U, 200U);

        check(write_bytes(&child_io, offset, patch.data(), patch.size()),
            "vmdk standalone child partial write across extent boundary");
        check(apply_write(&expected, offset, patch),
            "vmdk applies standalone cross-extent write expected");
        const std::vector<std::uint8_t> zeros(static_cast<std::size_t>(kGrain), 0U);

        check(write_bytes(&child_io, 9U * kGrain, zeros.data(), zeros.size()),
            "vmdk standalone child full zero write");
        check(apply_write(&expected, 9U * kGrain, zeros),
            "vmdk applies standalone zero write expected");
        check(read_bytes(&child_io, 0U, static_cast<std::size_t>(kSize)) == expected,
            "vmdk standalone child COW content matches");
        check(byteio_flush(&child_io.io) == BYTEIO_STATUS_OK, "vmdk standalone child flush");
        img_instance_close(&child_io);
    }

    {
        vmdk_descriptor updated{};
        const std::string text = read_text_file(child);

        check(text.size() == 10240U, "vmdk standalone child descriptor size stays 10240");
        check(vmdk_descriptor_parse(text.c_str(), text.size(), &updated) == IMG_STATUS_OK,
            "vmdk parses updated standalone child descriptor");
        check(updated.cid != 0x33334444U, "vmdk standalone child first write updates CID");
        check(updated.parent_cid == base_info.cid &&
                  updated.has_parent_file_hint != 0 &&
                  std::string(updated.parent_file_name_hint) == "base.vmdk",
            "vmdk standalone child parent fields preserved after CID update");
        {
            std::vector<std::uint8_t> tail(64U, 0xffU);

            check(read_file_at(child, 10240U - 64U, tail.data(), tail.size()),
                "vmdk reads standalone child descriptor tail");
            check(all_equal(tail, 0U), "vmdk standalone child descriptor padding preserved");
        }
    }
    {
        img_instance reopened{};

        check(open_vmdk(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &reopened) == IMG_STATUS_OK &&
                  read_bytes(&reopened, 0U, static_cast<std::size_t>(kSize)) == expected,
            "vmdk standalone child reopens with COW content");
        img_instance_close(&reopened);
    }
    check(verify_snapshot_unchanged(dir.path(), snapshot),
        "vmdk standalone child leaves base files unchanged");
}

void test_parent_child_multilevel_and_cid_invalidation()
{
    constexpr std::uint64_t kSize = 1ULL * 1024ULL * 1024ULL;
    constexpr std::uint64_t kGrain = kGrainBytes;
    TempDir dir("vmdk-child-multilevel");
    const std::string base = (dir.path() / "base.vmdk").string();
    const std::string child1 = (dir.path() / "child1.vmdk").string();
    const std::string child2 = (dir.path() / "child2.vmdk").string();
    img_instance io{};
    std::vector<std::uint8_t> base_bytes_before;
    std::vector<std::uint8_t> child1_bytes_before;
    std::vector<std::uint8_t> expected(static_cast<std::size_t>(kSize), 0U);

    check(open_vmdk(base, IMG_OPEN_FLAG_MUST_CREATE, kSize, &io) == IMG_STATUS_OK,
        "vmdk multilevel creates base");
    {
        const std::vector<std::uint8_t> grain0 = make_pattern(0xAAU, static_cast<std::size_t>(kGrain));
        const std::vector<std::uint8_t> grain1 = make_pattern(0xBBU, static_cast<std::size_t>(kGrain));

        check(write_bytes(&io, 0U, grain0.data(), grain0.size()), "vmdk multilevel writes base grain 0");
        check(write_bytes(&io, kGrain, grain1.data(), grain1.size()), "vmdk multilevel writes base grain 1");
        check(apply_write(&expected, 0U, grain0), "vmdk multilevel applies base grain 0");
        check(apply_write(&expected, kGrain, grain1), "vmdk multilevel applies base grain 1");
    }
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk multilevel flushes base");
    img_instance_close(&io);
    check(read_file_all(base, &base_bytes_before), "vmdk snapshots multilevel base");

    check(create_child_image(child1, base, kSize, VMDK_PARENT_LINK_QEMU_VMWARE, &io) ==
              IMG_STATUS_OK,
        "vmdk creates first-level child");
    check(read_bytes(&io, 0U, static_cast<std::size_t>(kSize)) == expected,
        "vmdk first-level child reads base");
    {
        const std::vector<std::uint8_t> grain0 = make_pattern(0xCCU, static_cast<std::size_t>(kGrain));

        check(write_bytes(&io, 0U, grain0.data(), grain0.size()),
            "vmdk first-level child full grain write");
        check(apply_write(&expected, 0U, grain0), "vmdk applies first-level child grain");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk first-level child flush");
        img_instance_close(&io);
    }
    check(read_file_all(child1, &child1_bytes_before), "vmdk snapshots first-level child");

    check(create_child_image(child2, child1, kSize, VMDK_PARENT_LINK_QEMU_VMWARE, &io) ==
              IMG_STATUS_OK,
        "vmdk creates second-level child");
    check(read_bytes(&io, 0U, static_cast<std::size_t>(kSize)) == expected,
        "vmdk second-level child reads through first-level child and base");
    {
        const std::vector<std::uint8_t> patch = make_pattern(0xDDU, 20U);

        check(write_bytes(&io, 50U, patch.data(), patch.size()),
            "vmdk second-level child partial write");
        check(apply_write(&expected, 50U, patch), "vmdk applies second-level write expected");
        check(read_bytes(&io, 0U, static_cast<std::size_t>(kSize)) == expected,
            "vmdk second-level child COW copies first-level grain");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk second-level child flush");
        img_instance_close(&io);
    }
    {
        std::vector<std::uint8_t> child1_after;

        check(read_file_all(child1, &child1_after) && child1_after == child1_bytes_before,
            "vmdk second-level child leaves parent child file unchanged");
    }
    {
        img_instance reopened{};

        check(open_vmdk(child2, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &reopened) == IMG_STATUS_OK &&
                  read_bytes(&reopened, 0U, static_cast<std::size_t>(kSize)) == expected,
            "vmdk second-level child reopens with content");
        img_instance_close(&reopened);
    }
    {
        img_instance child1_io{};
        const std::uint8_t byte = 0x7EU;

        check(open_vmdk(child1, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &child1_io) == IMG_STATUS_OK,
            "vmdk reopens first-level child for CID update");
        check(write_bytes(&child1_io, 4U * kGrain, &byte, 1U),
            "vmdk writes first-level child to update its CID");
        check(byteio_flush(&child1_io.io) == BYTEIO_STATUS_OK, "vmdk flushes first-level CID update");
        img_instance_close(&child1_io);
    }
    {
        img_instance stale{};

        check(open_vmdk(child2, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &stale) ==
                  IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects grandchild after parent CID changes");
    }
    {
        std::vector<std::uint8_t> base_after;

        check(read_file_all(base, &base_after) && base_after == base_bytes_before,
            "vmdk multilevel writes leave base bytes unchanged");
    }
}

void test_parent_child_virtualbox()
{
    constexpr std::uint64_t kSize = 1ULL * 1024ULL * 1024ULL;
    constexpr std::uint64_t kSplit = 512ULL * 1024ULL;

    {
        TempDir dir("vmdk-child-vb-standalone");
        const std::string base = (dir.path() / "base.vmdk").string();
        const std::string child = (dir.path() / "vbchild.vmdk").string();
        img_instance io{};
        vmdk_descriptor base_desc{};
        std::map<std::string, std::vector<std::uint8_t>> snapshot;
        std::vector<std::uint8_t> expected = make_pattern(0x40U, static_cast<std::size_t>(kSize));

        check(open_vmdk(base, IMG_OPEN_FLAG_MUST_CREATE, kSize, &io) == IMG_STATUS_OK,
            "vmdk VB standalone creates base");
        check(write_bytes(&io, 0U, expected.data(), expected.size()), "vmdk VB standalone writes base");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk VB standalone flushes base");
        img_instance_close(&io);
        check(parse_disk_descriptor(base, true, &base_desc), "vmdk VB standalone parses base descriptor");
        check(snapshot_directory(dir.path(), &snapshot), "vmdk VB standalone snapshots base");

        check(open_vmdk_options(
                  child,
                  IMG_OPEN_FLAG_MUST_CREATE,
                  VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_SPARSE,
                  kSize,
                  kSplit,
                  &io) == IMG_STATUS_OK,
            "vmdk VB standalone creates split sparse child extents");
        img_instance_close(&io);

        {
            const std::string text =
                "# Disk DescriptorFile\n"
                "version=1\n"
                "CID=44445555\n"
                "parentCID=ffffffff\n"
                "createType=\"twoGbMaxExtentSparse\"\n"
                "\n"
                "# Extent description\n"
                "RW 1024 SPARSE \"vbchild-s001.vmdk\"\n"
                "RW 1024 SPARSE \"vbchild-s002.vmdk\"\n"
                "\n"
                "# The Disk Data Base\n"
                "#DDB\n"
                "\n"
                "ddb.adapterType = \"ide\"\n"
                "ddb.geometry.cylinders = \"2\"\n"
                "ddb.geometry.heads = \"16\"\n"
                "ddb.geometry.sectors = \"63\"\n"
                "ddb.virtualHWVersion = \"4\"\n"
                "ddb.uuid.image = \"11111111-2222-3333-4444-555555555555\"\n"
                "ddb.uuid.parent = \"" + uuid_string(base_desc.ddb.uuid_image) + "\"\n"
                "ddb.uuid.modification = \"00000000-0000-0000-0000-000000000000\"\n"
                "ddb.uuid.parentmodification = \"00000000-0000-0000-0000-000000000000\"\n";
            vmdk_descriptor parsed{};

            check(write_text_file(child, text), "vmdk VB standalone writes compact descriptor");
            check(parse_disk_descriptor(child, false, &parsed) &&
                      parsed.parent_cid == VMDK_CID_NO_PARENT &&
                      parsed.has_parent_file_hint == 0 &&
                      parsed.ddb.has_uuid_parent != 0 &&
                      std::memcmp(parsed.ddb.uuid_parent, base_desc.ddb.uuid_image, 16U) == 0,
                "vmdk VB standalone descriptor has parent CID ffffffff, no hint, DDB parent UUID");
        }

        check(open_vmdk(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
            "vmdk opens VirtualBox-style DDB UUID child in same directory");
        check(read_bytes(&io, 0U, static_cast<std::size_t>(kSize)) == expected,
            "vmdk VB child reads parent data through DDB UUID scan");
        {
            const std::vector<std::uint8_t> patch = make_pattern(0x8DU, 24U);

            check(write_bytes(&io, 1000U, patch.data(), patch.size()), "vmdk VB child partial write");
            check(apply_write(&expected, 1000U, patch), "vmdk applies VB child write expected");
            check(read_bytes(&io, 0U, static_cast<std::size_t>(kSize)) == expected,
                "vmdk VB child COW copies parent grain");
            check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk VB child flush");
            img_instance_close(&io);
        }
        {
            vmdk_descriptor updated{};

            check(parse_disk_descriptor(child, false, &updated),
                "vmdk parses VB child descriptor after write");
            check(updated.cid != 0x44445555U, "vmdk VB standalone child updates descriptor CID");
            check(updated.parent_cid == VMDK_CID_NO_PARENT &&
                      updated.has_parent_file_hint == 0,
                "vmdk VB child parent link fields preserved after CID update");
        }
        {
            img_instance reopened{};

            check(open_vmdk(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &reopened) == IMG_STATUS_OK &&
                      read_bytes(&reopened, 0U, static_cast<std::size_t>(kSize)) == expected,
                "vmdk VB standalone child reopens with content");
            img_instance_close(&reopened);
        }
        check(verify_snapshot_unchanged(dir.path(), snapshot),
            "vmdk VB standalone child leaves base unchanged");
    }

    {
        TempDir dir("vmdk-child-vb-embedded");
        const std::string base = (dir.path() / "base.vmdk").string();
        const std::string child = (dir.path() / "vbmono.vmdk").string();
        img_instance io{};
        vmdk_descriptor base_desc{};
        std::map<std::string, std::vector<std::uint8_t>> snapshot;
        const std::vector<std::uint8_t> pattern = make_pattern(0x50U, static_cast<std::size_t>(kSize));
        std::vector<std::uint8_t> expected = pattern;

        check(open_vmdk(base, IMG_OPEN_FLAG_MUST_CREATE, kSize, &io) == IMG_STATUS_OK,
            "vmdk VB embedded creates base");
        check(write_bytes(&io, 0U, pattern.data(), pattern.size()), "vmdk VB embedded writes base");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk VB embedded flushes base");
        img_instance_close(&io);
        check(parse_disk_descriptor(base, true, &base_desc), "vmdk VB embedded parses base descriptor");
        check(snapshot_directory(dir.path(), &snapshot), "vmdk VB embedded snapshots base");

        check(create_valid_image(child, kSize), "vmdk VB embedded creates child image");
        {
            const std::string text = build_descriptor(
                "monolithicSparse",
                "RW 2048 SPARSE \"vbmono.vmdk\"\n",
                "55556666",
                "ffffffff",
                "",
                "ddb.uuid.image = \"22222222-3333-4444-5555-666666666666\"\n"
                "ddb.uuid.parent = \"" + uuid_string(base_desc.ddb.uuid_image) + "\"\n"
                "ddb.uuid.modification = \"00000000-0000-0000-0000-000000000000\"\n"
                "ddb.uuid.parentmodification = \"00000000-0000-0000-0000-000000000000\"\n");

            check(replace_descriptor(child, text), "vmdk VB embedded writes child descriptor");
        }
        check(open_vmdk(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
            "vmdk opens Vertex-style embedded child with DDB UUID parent");
        check(read_bytes(&io, 0U, static_cast<std::size_t>(kSize)) == expected,
            "vmdk VB embedded child reads parent data");
        {
            const std::vector<std::uint8_t> patch = make_pattern(0x9BU, 16U);

            check(write_bytes(&io, 64U, patch.data(), patch.size()), "vmdk VB embedded child partial write");
            check(apply_write(&expected, 64U, patch), "vmdk applies VB embedded write expected");
            check(read_bytes(&io, 0U, static_cast<std::size_t>(kSize)) == expected,
                "vmdk VB embedded child COW copies parent grain");
            check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk VB embedded child flush");
            img_instance_close(&io);
        }
        {
            vmdk_descriptor updated{};

            check(parse_disk_descriptor(child, true, &updated) && updated.cid != 0x55556666U,
                "vmdk VB embedded child CID updated in place");
        }
        check(verify_snapshot_unchanged(dir.path(), snapshot),
            "vmdk VB embedded child leaves base unchanged");
    }

    {
        TempDir dir("vmdk-child-vb-uuid");
        const std::string base = (dir.path() / "base.vmdk").string();
        const std::string decoy = (dir.path() / "decoy.vmdk").string();
        const std::string child = (dir.path() / "child.vmdk").string();
        const std::string child_mismatch = (dir.path() / "child-mismatch.vmdk").string();
        const std::string child_zero_mod = (dir.path() / "child-zero-mod.vmdk").string();
        const std::string child_missing = (dir.path() / "child-missing.vmdk").string();
        img_instance io{};
        vmdk_descriptor base_desc{};
        const std::vector<std::uint8_t> base_pattern = make_pattern(0x60U, static_cast<std::size_t>(kSize));
        const std::string mod_uuid = "12345678-1234-1234-1234-123456789abc";
        const std::string decoy_mod_uuid = "87654321-4321-4321-4321-cba987654321";
        std::map<std::string, std::vector<std::uint8_t>> snapshot;

        check(open_vmdk(base, IMG_OPEN_FLAG_MUST_CREATE, kSize, &io) == IMG_STATUS_OK,
            "vmdk VB UUID test creates base");
        check(write_bytes(&io, 0U, base_pattern.data(), base_pattern.size()),
            "vmdk VB UUID test writes base");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk VB UUID test flushes base");
        img_instance_close(&io);
        {
            std::string text = read_descriptor_text(base);
            const std::string zero_uuid = "ddb.uuid.modification = \"00000000-0000-0000-0000-000000000000\"";
            const std::string wanted_uuid = "ddb.uuid.modification = \"" + mod_uuid + "\"";
            const auto pos = text.find(zero_uuid);

            check(pos != std::string::npos, "vmdk VB UUID test finds base modification UUID");
            if (pos != std::string::npos) {
                text.replace(pos, zero_uuid.size(), wanted_uuid);
            }
            check(replace_descriptor(base, text), "vmdk VB UUID test patches base modification UUID");
        }
        check(parse_disk_descriptor(base, true, &base_desc) &&
                  base_desc.ddb.has_uuid_modification != 0,
            "vmdk VB UUID test parses patched base descriptor");
        check(copy_file_to(base, decoy), "vmdk VB UUID test copies decoy candidate");
        {
            std::string text = read_descriptor_text(decoy);
            const std::string wanted = "ddb.uuid.modification = \"" + mod_uuid + "\"";
            const std::string replacement = "ddb.uuid.modification = \"" + decoy_mod_uuid + "\"";
            const auto pos = text.find(wanted);

            check(pos != std::string::npos, "vmdk VB UUID test finds decoy modification UUID");
            if (pos != std::string::npos) {
                text.replace(pos, wanted.size(), replacement);
            }
            check(replace_descriptor(decoy, text), "vmdk VB UUID test patches decoy modification UUID");
        }
        {
            img_instance decoy_io{};
            const std::vector<std::uint8_t> decoy_pattern = make_pattern(0x99U, static_cast<std::size_t>(kSize));

            check(open_vmdk(decoy, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &decoy_io) == IMG_STATUS_OK,
                "vmdk VB UUID test opens decoy candidate as base");
            check(write_bytes(&decoy_io, 0U, decoy_pattern.data(), decoy_pattern.size()),
                "vmdk VB UUID test writes decoy content");
            check(byteio_flush(&decoy_io.io) == BYTEIO_STATUS_OK, "vmdk VB UUID test flushes decoy");
            img_instance_close(&decoy_io);
        }
        check(snapshot_directory(dir.path(), &snapshot), "vmdk VB UUID test snapshots directory");

        auto make_vb_child = [&](const std::string& path,
                                 const std::string& cid,
                                 const std::string& image_uuid,
                                 const std::string& parent_uuid,
                                 const std::string& parent_mod) {
            const std::string text = build_descriptor(
                "monolithicSparse",
                "RW 2048 SPARSE \"" + std::filesystem::path(path).filename().string() + "\"\n",
                cid,
                "ffffffff",
                "",
                "ddb.uuid.image = \"" + image_uuid + "\"\n"
                "ddb.uuid.parent = \"" + parent_uuid + "\"\n"
                "ddb.uuid.modification = \"00000000-0000-0000-0000-000000000000\"\n"
                "ddb.uuid.parentmodification = \"" + parent_mod + "\"\n");

            return create_valid_image(path, kSize) && replace_descriptor(path, text);
        };

        check(make_vb_child(
                  child,
                  "66667777",
                  "33333333-4444-5555-6666-777777777777",
                  uuid_string(base_desc.ddb.uuid_image),
                  mod_uuid),
            "vmdk VB UUID test creates child matching parent modification");
        check(open_vmdk(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK &&
                  read_bytes(&io, 0U, static_cast<std::size_t>(kSize)) == base_pattern,
            "vmdk VB UUID scan selects unique modification match over decoy");
        if (io.context != nullptr) {
            img_instance_close(&io);
        }
        memset(&io, 0, sizeof(io));

        check(make_vb_child(
                  child_mismatch,
                  "66667778",
                  "33333333-4444-5555-6666-888888888888",
                  uuid_string(base_desc.ddb.uuid_image),
                  "99999999-aaaa-bbbb-cccc-dddddddddddd"),
            "vmdk VB UUID test creates child with mismatching modification");
        check(open_vmdk(child_mismatch, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                  IMG_STATUS_LAYOUT_ERROR,
            "vmdk VB UUID scan rejects modification mismatch");

        check(make_vb_child(
                  child_zero_mod,
                  "66667779",
                  "33333333-4444-5555-6666-999999999999",
                  uuid_string(base_desc.ddb.uuid_image),
                  "00000000-0000-0000-0000-000000000000"),
            "vmdk VB UUID test creates child without modification check");
        check(open_vmdk(child_zero_mod, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                  IMG_STATUS_LAYOUT_ERROR,
            "vmdk VB UUID scan rejects multiple parent candidates");

        check(make_vb_child(
                  child_missing,
                  "6666777a",
                  "33333333-4444-5555-6666-aaaaaaaaaaaa",
                  "bbbbbbbb-cccc-dddd-eeee-ffffffffffff",
                  "00000000-0000-0000-0000-000000000000"),
            "vmdk VB UUID test creates child with unknown parent UUID");
        check(open_vmdk(child_missing, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                  IMG_STATUS_NOT_FOUND,
            "vmdk VB UUID scan reports missing parent NOT_FOUND");
        check(verify_snapshot_unchanged(dir.path(), snapshot),
            "vmdk VB UUID scans leave candidate files unchanged");
    }

    {
        TempDir dir("vmdk-child-vb-create");
        const std::string base = (dir.path() / "base.vmdk").string();
        const std::string child = (dir.path() / "vbcreated.vmdk").string();
        img_instance io{};
        vmdk_descriptor base_desc{};
        vmdk_descriptor child_desc{};
        std::map<std::string, std::vector<std::uint8_t>> snapshot;
        std::vector<std::uint8_t> expected = make_pattern(0x70U, static_cast<std::size_t>(kSize));

        check(open_vmdk(base, IMG_OPEN_FLAG_MUST_CREATE, kSize, &io) == IMG_STATUS_OK,
            "vmdk VB creation creates base");
        check(write_bytes(&io, 0U, expected.data(), expected.size()), "vmdk VB creation writes base");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk VB creation flushes base");
        img_instance_close(&io);
        check(parse_disk_descriptor(base, true, &base_desc), "vmdk VB creation parses base descriptor");
        check(snapshot_directory(dir.path(), &snapshot), "vmdk VB creation snapshots base");

        check(create_child_image(child, base, 0U, VMDK_PARENT_LINK_VIRTUALBOX, &io) ==
                  IMG_STATUS_OK,
            "vmdk VB creation derives capacity from parent");
        check(io.io.size_bytes == kSize, "vmdk VB created child size derives from parent");
        check(parse_disk_descriptor(child, true, &child_desc),
            "vmdk VB creation parses created child descriptor");
        check(child_desc.parent_cid == VMDK_CID_NO_PARENT &&
                  child_desc.has_parent_file_hint == 0 &&
                  child_desc.ddb.has_uuid_parent != 0 &&
                  std::memcmp(child_desc.ddb.uuid_parent, base_desc.ddb.uuid_image, 16U) == 0,
            "vmdk VB created child uses parentCID ffffffff, no hint and DDB parent UUID");
        check(read_bytes(&io, 0U, static_cast<std::size_t>(kSize)) == expected,
            "vmdk VB created child reads parent");
        {
            const std::vector<std::uint8_t> patch = make_pattern(0xA1U, 12U);

            check(write_bytes(&io, 300U, patch.data(), patch.size()),
                "vmdk VB created child writes COW");
            check(apply_write(&expected, 300U, patch), "vmdk VB creation applies expected");
            check(read_bytes(&io, 0U, static_cast<std::size_t>(kSize)) == expected,
                "vmdk VB created child COW content");
            check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk VB created child flush");
            img_instance_close(&io);
        }
        {
            img_instance reopened{};

            check(open_vmdk(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &reopened) == IMG_STATUS_OK &&
                      read_bytes(&reopened, 0U, static_cast<std::size_t>(kSize)) == expected,
                "vmdk VB created child reopens via DDB UUID scan");
            img_instance_close(&reopened);
        }
        check(verify_snapshot_unchanged(dir.path(), snapshot),
            "vmdk VB creation leaves base unchanged");
    }
}

void test_parent_child_errors_limits_and_creation()
{
    constexpr std::uint64_t kSmall = 128ULL * 1024ULL;
    constexpr std::uint64_t kSmallSectors = kSmall / kSector;

    {
        TempDir dir("vmdk-child-errors");
        const std::string base = (dir.path() / "base.vmdk").string();
        img_instance io{};
        vmdk_file_info base_info{};
        std::map<std::string, std::vector<std::uint8_t>> snapshot;

        check(open_vmdk(base, IMG_OPEN_FLAG_MUST_CREATE, kSmall, &io) == IMG_STATUS_OK,
            "vmdk child errors creates base");
        check(vmdk_file_get_info(&io, &base_info) == IMG_STATUS_OK, "vmdk child errors base info");
        img_instance_close(&io);
        check(snapshot_directory(dir.path(), &snapshot), "vmdk child errors snapshots base");

        {
            const std::string child = (dir.path() / "missing.vmdk").string();
            const std::string text = build_descriptor(
                "monolithicSparse",
                "RW " + std::to_string(kSmallSectors) + " SPARSE \"missing.vmdk\"\n",
                "51234567",
                hex_cid(base_info.cid),
                "absent.vmdk",
                "");

            check(create_monolithic_descriptor_image(child, kSmall, text),
                "vmdk child errors writes missing-hint child");
            check(open_vmdk(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_NOT_FOUND,
                "vmdk missing parent hint reports NOT_FOUND");
        }
        {
            const std::string child = (dir.path() / "onlycid.vmdk").string();
            const std::string text = build_descriptor(
                "monolithicSparse",
                "RW " + std::to_string(kSmallSectors) + " SPARSE \"onlycid.vmdk\"\n",
                "51234568",
                hex_cid(base_info.cid),
                "",
                "");

            check(create_monolithic_descriptor_image(child, kSmall, text),
                "vmdk child errors writes only-CID child");
            check(open_vmdk(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_NOT_FOUND,
                "vmdk parentCID without hint or UUID reports NOT_FOUND");
        }
        {
            const std::string child = (dir.path() / "cidmismatch.vmdk").string();
            const std::uint32_t wrong_cid =
                (base_info.cid == 0x11111111U) ? 0x22222222U : 0x11111111U;
            const std::string text = build_descriptor(
                "monolithicSparse",
                "RW " + std::to_string(kSmallSectors) + " SPARSE \"cidmismatch.vmdk\"\n",
                "51234569",
                hex_cid(wrong_cid),
                "base.vmdk",
                "");

            check(create_monolithic_descriptor_image(child, kSmall, text),
                "vmdk child errors writes CID-mismatch child");
            check(open_vmdk(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
                "vmdk parent CID mismatch reports LAYOUT_ERROR");
        }
        {
            const std::string child = (dir.path() / "capacity.vmdk").string();
            const std::string text = build_descriptor(
                "monolithicSparse",
                "RW " + std::to_string(kSmallSectors * 2U) + " SPARSE \"capacity.vmdk\"\n",
                "5123456a",
                hex_cid(base_info.cid),
                "base.vmdk",
                "");

            check(create_monolithic_descriptor_image(child, kSmall * 2U, text),
                "vmdk child errors writes capacity-mismatch child");
            check(open_vmdk(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
                "vmdk parent capacity mismatch reports LAYOUT_ERROR");
        }
        {
            const std::string child = (dir.path() / "absolute.vmdk").string();
            const std::string text = build_descriptor(
                "monolithicSparse",
                "RW " + std::to_string(kSmallSectors) + " SPARSE \"absolute.vmdk\"\n",
                "5123456b",
                hex_cid(base_info.cid),
                base,
                "");

            check(create_monolithic_descriptor_image(child, kSmall, text),
                "vmdk child errors writes absolute-hint child");
            check(open_vmdk(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
                "vmdk parent hint rejects absolute path");
        }
        {
            const std::string child = (dir.path() / "uuidmismatch.vmdk").string();
            const std::string text = build_descriptor(
                "monolithicSparse",
                "RW " + std::to_string(kSmallSectors) + " SPARSE \"uuidmismatch.vmdk\"\n",
                "5123456c",
                "ffffffff",
                "base.vmdk",
                "ddb.uuid.parent = \"deadbeef-dead-beef-dead-beefdeadbeef\"\n");

            check(create_monolithic_descriptor_image(child, kSmall, text),
                "vmdk child errors writes UUID-mismatch child");
            check(open_vmdk(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
                "vmdk parent hint with DDB UUID mismatch reports LAYOUT_ERROR");
        }
        {
            const std::string child = (dir.path() / "hintonly.vmdk").string();
            const std::string text = build_descriptor(
                "monolithicSparse",
                "RW " + std::to_string(kSmallSectors) + " SPARSE \"hintonly.vmdk\"\n",
                "5123456d",
                "ffffffff",
                "base.vmdk",
                "");

            check(create_monolithic_descriptor_image(child, kSmall, text),
                "vmdk child errors writes hint-only child");
            check(open_vmdk(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
                "vmdk parent hint without CID or UUID reports LAYOUT_ERROR");
        }
        check(verify_snapshot_unchanged(dir.path(), snapshot),
            "vmdk child error opens leave base unchanged");
    }

    {
        TempDir dir("vmdk-child-paths");
        const std::filesystem::path sub = dir.path() / "sub";
        const std::string base = (dir.path() / "base.vmdk").string();
        const std::string sub_base = (dir.path() / "sub" / "base.vmdk").string();
        const std::string escape_child = (dir.path() / "sub" / "escape.vmdk").string();
        const std::string hinted_child = (dir.path() / "hinted.vmdk").string();
        const std::string created_child = (dir.path() / "created.vmdk").string();
        const std::string vb_sub_child = (dir.path() / "vbsub.vmdk").string();
        img_instance io{};
        vmdk_file_info base_info{};
        vmdk_file_info sub_info{};
        const std::vector<std::uint8_t> pattern = make_pattern(0x3CU, static_cast<std::size_t>(kSmall));

        std::error_code error;

        std::filesystem::create_directories(sub, error);
        check(!error, "vmdk child paths creates subdirectory");
        check(open_vmdk(base, IMG_OPEN_FLAG_MUST_CREATE, kSmall, &io) == IMG_STATUS_OK,
            "vmdk child paths creates root base");
        check(vmdk_file_get_info(&io, &base_info) == IMG_STATUS_OK, "vmdk child paths root base info");
        img_instance_close(&io);
        check(open_vmdk(sub_base, IMG_OPEN_FLAG_MUST_CREATE, kSmall, &io) == IMG_STATUS_OK,
            "vmdk child paths creates subdirectory base");
        check(write_bytes(&io, 0U, pattern.data(), pattern.size()),
            "vmdk child paths writes subdirectory base");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk child paths flushes subdirectory base");
        check(vmdk_file_get_info(&io, &sub_info) == IMG_STATUS_OK,
            "vmdk child paths subdirectory base info");
        img_instance_close(&io);

        {
            const std::string text = build_descriptor(
                "monolithicSparse",
                "RW " + std::to_string(kSmallSectors) + " SPARSE \"escape.vmdk\"\n",
                "61234567",
                hex_cid(base_info.cid),
                "../base.vmdk",
                "");

            check(create_monolithic_descriptor_image(escape_child, kSmall, text),
                "vmdk child paths writes escape child");
            check(open_vmdk(escape_child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
                "vmdk parent hint rejects directory escape");
        }
        {
            const std::string text = build_descriptor(
                "monolithicSparse",
                "RW " + std::to_string(kSmallSectors) + " SPARSE \"hinted.vmdk\"\n",
                "61234568",
                hex_cid(sub_info.cid),
                "sub/base.vmdk",
                "");

            check(create_monolithic_descriptor_image(hinted_child, kSmall, text),
                "vmdk child paths writes subdirectory hint child");
            check(open_vmdk(hinted_child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK &&
                      read_bytes(&io, 0U, static_cast<std::size_t>(kSmall)) == pattern,
                "vmdk parent hint allows relative subdirectory parent");
            if (io.context != nullptr) {
                img_instance_close(&io);
            }
            memset(&io, 0, sizeof(io));
        }
        check(create_child_image(
                  created_child,
                  sub_base,
                  0U,
                  VMDK_PARENT_LINK_QEMU_VMWARE,
                  &io) == IMG_STATUS_OK,
            "vmdk child creation allows parent in child directory subtree");
        {
            vmdk_descriptor child_desc{};

            check(parse_disk_descriptor(created_child, true, &child_desc) &&
                      child_desc.has_parent_file_hint != 0 &&
                      std::string(child_desc.parent_file_name_hint) == "sub/base.vmdk",
                "vmdk child creation stores subdirectory-relative hint");
            img_instance_close(&io);
        }
        check(create_child_image(
                  vb_sub_child,
                  sub_base,
                  kSmall,
                  VMDK_PARENT_LINK_VIRTUALBOX,
                  &io) == IMG_STATUS_LAYOUT_ERROR,
            "vmdk VB child creation rejects parent in subdirectory");
        check(!std::filesystem::exists(vb_sub_child),
            "vmdk rejected VB subdirectory child creation leaves no file");
    }

    {
        TempDir dir("vmdk-child-cycle");
        const std::string self_path = (dir.path() / "self.vmdk").string();
        const std::string a_path = (dir.path() / "a.vmdk").string();
        const std::string b_path = (dir.path() / "b.vmdk").string();
        img_instance io{};

        {
            const std::string text = build_descriptor(
                "monolithicSparse",
                "RW " + std::to_string(kSmallSectors) + " SPARSE \"self.vmdk\"\n",
                "11111111",
                "11111111",
                "self.vmdk",
                "");

            check(create_monolithic_descriptor_image(self_path, kSmall, text),
                "vmdk child cycle writes self-referencing child");
            check(open_vmdk(self_path, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
                "vmdk self-referencing child reports LAYOUT_ERROR");
        }
        {
            const std::string text_a = build_descriptor(
                "monolithicSparse",
                "RW " + std::to_string(kSmallSectors) + " SPARSE \"a.vmdk\"\n",
                "11111111",
                "22222222",
                "b.vmdk",
                "");
            const std::string text_b = build_descriptor(
                "monolithicSparse",
                "RW " + std::to_string(kSmallSectors) + " SPARSE \"b.vmdk\"\n",
                "22222222",
                "11111111",
                "a.vmdk",
                "");

            check(create_monolithic_descriptor_image(a_path, kSmall, text_a),
                "vmdk child cycle writes two-node child A");
            check(create_monolithic_descriptor_image(b_path, kSmall, text_b),
                "vmdk child cycle writes two-node child B");
            check(open_vmdk(a_path, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
                "vmdk two-node parent cycle reports LAYOUT_ERROR");
        }
    }

    {
        TempDir dir("vmdk-child-depth");
        constexpr std::uint32_t kChainFiles = 65U;
        constexpr std::uint64_t kChainSize = 64ULL * 1024ULL;
        constexpr std::uint64_t kChainSectors = kChainSize / kSector;

        auto chain_name = [](std::uint32_t index) {
            char buffer[32];

            std::snprintf(buffer, sizeof(buffer), "n%02u.vmdk", static_cast<unsigned>(index));
            return std::string(buffer);
        };
        auto chain_cid = [](std::uint32_t index) {
            return std::uint32_t(0x10000000U + index);
        };

        for (std::uint32_t i = 0U; i < kChainFiles; ++i) {
            const std::string path = (dir.path() / chain_name(i)).string();

            check(create_valid_image(path, kChainSize),
                "vmdk depth chain creates image " + std::to_string(i));
        }
        for (std::uint32_t i = 0U; i < 63U; ++i) {
            const std::string text = build_descriptor(
                "monolithicSparse",
                "RW " + std::to_string(kChainSectors) + " SPARSE \"" + chain_name(i) + "\"\n",
                hex_cid(chain_cid(i)),
                hex_cid(chain_cid(i + 1U)),
                chain_name(i + 1U),
                "");

            check(replace_descriptor((dir.path() / chain_name(i)).string(), text),
                "vmdk depth chain patches link " + std::to_string(i));
        }
        {
            const std::string text = build_descriptor(
                "monolithicSparse",
                "RW " + std::to_string(kChainSectors) + " SPARSE \"" + chain_name(63U) + "\"\n",
                hex_cid(chain_cid(63U)),
                "ffffffff",
                "",
                "");

            check(replace_descriptor((dir.path() / chain_name(63U)).string(), text),
                "vmdk depth chain patches base link 63");
        }
        {
            const std::string text = build_descriptor(
                "monolithicSparse",
                "RW " + std::to_string(kChainSectors) + " SPARSE \"" + chain_name(64U) + "\"\n",
                hex_cid(chain_cid(64U)),
                "ffffffff",
                "",
                "");

            check(replace_descriptor((dir.path() / chain_name(64U)).string(), text),
                "vmdk depth chain patches extra base link 64");
        }
        const std::vector<std::uint8_t> pattern = make_pattern(0x71U, static_cast<std::size_t>(kChainSize));

        {
            img_instance base_io{};

            check(open_vmdk(
                      (dir.path() / chain_name(63U)).string(),
                      IMG_OPEN_FLAG_OPEN_EXISTING,
                      0U,
                      &base_io) == IMG_STATUS_OK,
                "vmdk depth chain opens deepest base");
            check(write_bytes(&base_io, 0U, pattern.data(), pattern.size()),
                "vmdk depth chain writes deepest base");
            check(byteio_flush(&base_io.io) == BYTEIO_STATUS_OK, "vmdk depth chain flushes deepest base");
            img_instance_close(&base_io);
        }
        {
            img_instance chain_io{};

            check(open_vmdk(
                      (dir.path() / chain_name(0U)).string(),
                      IMG_OPEN_FLAG_OPEN_EXISTING,
                      0U,
                      &chain_io) == IMG_STATUS_OK,
                "vmdk accepts parent chain of 64 links");
            check(read_bytes(&chain_io, 0U, static_cast<std::size_t>(kChainSize)) == pattern,
                "vmdk reads through 64-level parent chain");
            img_instance_close(&chain_io);
        }
        {
            const std::string text = build_descriptor(
                "monolithicSparse",
                "RW " + std::to_string(kChainSectors) + " SPARSE \"" + chain_name(63U) + "\"\n",
                hex_cid(chain_cid(63U)),
                hex_cid(chain_cid(64U)),
                chain_name(64U),
                "");

            check(replace_descriptor((dir.path() / chain_name(63U)).string(), text),
                "vmdk depth chain extends link 63 to 65th image");
        }
        {
            img_instance too_deep{};

            check(open_vmdk(
                      (dir.path() / chain_name(0U)).string(),
                      IMG_OPEN_FLAG_OPEN_EXISTING,
                      0U,
                      &too_deep) == IMG_STATUS_LAYOUT_ERROR,
                "vmdk rejects parent chain beyond 64 links");
        }
    }

    {
        TempDir dir("vmdk-child-create-errors");
        const std::string base = (dir.path() / "base.vmdk").string();
        const std::string no_uuid_parent = (dir.path() / "no-uuid.vmdk").string();
        const std::string existing = (dir.path() / "existing.vmdk").string();
        img_instance io{};
        std::map<std::string, std::vector<std::uint8_t>> snapshot;
        std::filesystem::path sub = dir.path() / "sub";
        std::error_code error;

        std::filesystem::create_directories(sub, error);
        check(open_vmdk(base, IMG_OPEN_FLAG_MUST_CREATE, kSmall, &io) == IMG_STATUS_OK,
            "vmdk child create errors creates base");
        img_instance_close(&io);
        {
            const std::string text = build_descriptor(
                "monolithicSparse",
                "RW " + std::to_string(kSmallSectors) + " SPARSE \"no-uuid.vmdk\"\n",
                "77778888",
                "ffffffff",
                "",
                "");

            check(create_monolithic_descriptor_image(no_uuid_parent, kSmall, text),
                "vmdk child create errors writes parent without UUID");
        }
        check(create_valid_image(existing, kSmall), "vmdk child create errors creates existing target");
        check(snapshot_directory(dir.path(), &snapshot), "vmdk child create errors snapshots directory");

        {
            const std::string missing = (dir.path() / "missing-child.vmdk").string();

            check(create_child_image(
                      missing,
                      (dir.path() / "absent.vmdk").string(),
                      kSmall,
                      VMDK_PARENT_LINK_QEMU_VMWARE,
                      &io) == IMG_STATUS_NOT_FOUND,
                "vmdk child creation with missing parent reports NOT_FOUND");
            check(!std::filesystem::exists(missing),
                "vmdk child creation missing parent leaves no file");
        }
        {
            const std::string mismatched = (dir.path() / "mismatch-child.vmdk").string();

            check(create_child_image(
                      mismatched,
                      base,
                      kSmall * 2U,
                      VMDK_PARENT_LINK_QEMU_VMWARE,
                      &io) == IMG_STATUS_LAYOUT_ERROR,
                "vmdk child creation capacity mismatch reports LAYOUT_ERROR");
            check(!std::filesystem::exists(mismatched),
                "vmdk child creation capacity mismatch leaves no file");
        }
        {
            const std::string flat_child = (dir.path() / "flat-child.vmdk").string();
            vmdk_open_options options{};

            options.subformat = VMDK_SUBFORMAT_MONOLITHIC_FLAT;
            options.create_size_bytes = kSmall;
            options.create_parent_path = base.c_str();
            options.create_parent_link_type = VMDK_PARENT_LINK_QEMU_VMWARE;
            check(vmdk_open_with_options(
                      flat_child.c_str(),
                      IMG_OPEN_FLAG_MUST_CREATE,
                      &options,
                      &io) == IMG_STATUS_UNSUPPORTED,
                "vmdk child creation rejects non-monolithicSparse subformat");
            check(!std::filesystem::exists(flat_child),
                "vmdk unsupported child subformat leaves no file");
        }
        {
            const std::string bad_link = (dir.path() / "bad-link.vmdk").string();
            vmdk_open_options options{};

            options.subformat = VMDK_SUBFORMAT_MONOLITHIC_SPARSE;
            options.create_size_bytes = kSmall;
            options.create_parent_path = base.c_str();
            options.create_parent_link_type = 99U;
            check(vmdk_open_with_options(
                      bad_link.c_str(),
                      IMG_OPEN_FLAG_MUST_CREATE,
                      &options,
                      &io) == IMG_STATUS_INVALID_ARGUMENT,
                "vmdk child creation rejects invalid parent link type");
            check(!std::filesystem::exists(bad_link),
                "vmdk invalid parent link type leaves no file");
        }
        {
            const std::string outside = (sub / "outside.vmdk").string();

            check(create_child_image(
                      outside,
                      base,
                      kSmall,
                      VMDK_PARENT_LINK_QEMU_VMWARE,
                      &io) == IMG_STATUS_LAYOUT_ERROR,
                "vmdk child creation rejects parent outside child tree");
            check(!std::filesystem::exists(outside),
                "vmdk outside-tree child creation leaves no file");
        }
        {
            const std::string vb_no_uuid = (dir.path() / "vb-no-uuid.vmdk").string();

            check(create_child_image(
                      vb_no_uuid,
                      no_uuid_parent,
                      kSmall,
                      VMDK_PARENT_LINK_VIRTUALBOX,
                      &io) == IMG_STATUS_LAYOUT_ERROR,
                "vmdk VB child creation rejects parent without DDB image UUID");
            check(!std::filesystem::exists(vb_no_uuid),
                "vmdk VB child without parent UUID leaves no file");
        }
        check(create_child_image(
                  existing,
                  base,
                  kSmall,
                  VMDK_PARENT_LINK_QEMU_VMWARE,
                  &io) == IMG_STATUS_ALREADY_EXISTS,
            "vmdk child creation MUST_CREATE existing target reports ALREADY_EXISTS");
        {
            const std::string qchild = (dir.path() / "q-no-parent-uuid.vmdk").string();
            vmdk_descriptor child_desc{};
            img_instance qchild_io{};

            check(create_child_image(
                      qchild,
                      no_uuid_parent,
                      kSmall,
                      VMDK_PARENT_LINK_QEMU_VMWARE,
                      &io) == IMG_STATUS_OK,
                "vmdk QEMU child creation accepts parent without DDB UUID");
            img_instance_close(&io);
            check(parse_disk_descriptor(qchild, true, &child_desc) &&
                      child_desc.parent_cid == 0x77778888U &&
                      child_desc.has_parent_file_hint != 0 &&
                      vmdk_uuid_is_zero(child_desc.ddb.uuid_parent) != 0,
                "vmdk child from parent without UUID stores CID and hint only");
            check(open_vmdk(qchild, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &qchild_io) ==
                      IMG_STATUS_OK &&
                      all_equal(read_bytes(&qchild_io, 0U, static_cast<std::size_t>(kSmall)), 0U),
                "vmdk child from parent without UUID reopens via hint and CID");
            img_instance_close(&qchild_io);
        }
        check(verify_snapshot_unchanged(dir.path(), snapshot),
            "vmdk failed child creations leave existing files unchanged");
    }
}

std::vector<std::uint8_t> snapshot_file_bytes(const std::string& path)
{
    std::vector<std::uint8_t> data;

    (void)read_file_all(path, &data);
    return data;
}

img_status open_vmdk_options_zeroed(
    const std::string& path,
    std::uint32_t flags,
    std::uint32_t subformat,
    std::uint64_t create_size,
    std::uint32_t zeroed_grain,
    img_instance* io)
{
    vmdk_open_options options{};

    options.subformat = subformat;
    options.create_size_bytes = create_size;
    options.zeroed_grain = zeroed_grain;
    return vmdk_open_with_options(path.c_str(), flags, &options, io);
}

void test_safe_repair()
{
    constexpr std::uint64_t kPrimaryGd = 26U * kSector;
    constexpr std::uint64_t kRedundantGd = 21U * kSector;
    constexpr std::uint64_t kPrimaryGt = 27U * kSector;
    constexpr std::uint64_t kRedundantGt = 22U * kSector;

    {
        TempFile file("vmdk-repair-valid", ".vmdk");
        img_instance io{};
        vmdk_repair_result result{};

        check(create_valid_image(file.text()), "vmdk repair creates valid image");
        const std::vector<std::uint8_t> before = snapshot_file_bytes(file.text());

        check(open_vmdk(
                  file.text(),
                  IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                  0U,
                  &io) == IMG_STATUS_OK,
            "vmdk SAFE_REPAIR opens valid writable image");
        img_instance_close(&io);
        check(open_vmdk(
                  file.text(),
                  IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY |
                      IMG_OPEN_FLAG_SAFE_REPAIR,
                  0U,
                  &io) == IMG_STATUS_OK,
            "vmdk SAFE_REPAIR opens valid read-only image");
        img_instance_close(&io);
        check(snapshot_file_bytes(file.text()) == before,
            "vmdk SAFE_REPAIR leaves valid image bytes unchanged");

        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
            "vmdk opens valid image for internal check");
        check(vmdk_file_check_and_repair(&io, 0U, &result) == IMG_STATUS_OK &&
                  result.checked_extents == 1U &&
                  result.repaired_gd_copies == 0U &&
                  result.repaired_gt_copies == 0U,
            "vmdk internal check accepts valid image");
        check(vmdk_file_check_and_repair(&io, 0x80U, &result) == IMG_STATUS_INVALID_ARGUMENT,
            "vmdk internal check rejects unknown repair flags");
        check(vmdk_file_check_and_repair(&io, VMDK_REPAIR_SAFE, &result) == IMG_STATUS_OK &&
                  result.repaired_gd_copies == 0U &&
                  result.repaired_gt_copies == 0U,
            "vmdk internal safe repair accepts valid image");
        img_instance_close(&io);
    }

    {
        TempFile file("vmdk-repair-primary-gd", ".vmdk");
        img_instance io{};
        const std::vector<std::uint8_t> pattern = make_pattern(0x41U, 4096U);

        check(create_valid_image(file.text()), "vmdk creates image for primary GD repair");
        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK &&
                  write_bytes(&io, 0U, pattern.data(), pattern.size()),
            "vmdk writes data for primary GD repair");
        img_instance_close(&io);
        check(read_u32_file(file.text(), kPrimaryGd) == 27U &&
                  read_u32_file(file.text(), kRedundantGd) == 22U,
            "vmdk baseline GD entries for repair");
        check(patch_u32(file.text(), kPrimaryGd, 0U),
            "vmdk corrupts primary GD entry");
        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                  IMG_STATUS_LAYOUT_ERROR,
            "vmdk plain open rejects corrupt primary GD");
        check(open_vmdk(
                  file.text(),
                  IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                  0U,
                  &io) == IMG_STATUS_OK,
            "vmdk SAFE_REPAIR repairs corrupt primary GD");
        check(read_bytes(&io, 0U, pattern.size()) == pattern,
            "vmdk repaired primary GD reads data");
        img_instance_close(&io);
        check(read_u32_file(file.text(), kPrimaryGd) == 22U,
            "vmdk repaired primary GD copies redundant directory");
        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK &&
                  read_bytes(&io, 0U, pattern.size()) == pattern,
            "vmdk repaired primary GD reopens without repair");
        img_instance_close(&io);
    }

    {
        TempFile file("vmdk-repair-redundant-gd", ".vmdk");
        img_instance io{};
        const std::vector<std::uint8_t> pattern = make_pattern(0x52U, 4096U);

        check(create_valid_image(file.text()), "vmdk creates image for redundant GD repair");
        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK &&
                  write_bytes(&io, 0U, pattern.data(), pattern.size()),
            "vmdk writes data for redundant GD repair");
        img_instance_close(&io);
        check(patch_u32(file.text(), kRedundantGd, 0U),
            "vmdk corrupts redundant GD entry");
        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                  IMG_STATUS_LAYOUT_ERROR,
            "vmdk plain open rejects corrupt redundant GD");
        check(open_vmdk(
                  file.text(),
                  IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                  0U,
                  &io) == IMG_STATUS_OK &&
                  read_bytes(&io, 0U, pattern.size()) == pattern,
            "vmdk SAFE_REPAIR repairs corrupt redundant GD");
        img_instance_close(&io);
        check(read_u32_file(file.text(), kRedundantGd) == 27U,
            "vmdk repaired redundant GD copies primary directory");
        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
            "vmdk repaired redundant GD reopens without repair");
        img_instance_close(&io);
    }

    {
        TempFile file("vmdk-repair-primary-gt", ".vmdk");
        img_instance io{};
        const std::vector<std::uint8_t> pattern = make_pattern(0x63U, 4096U);

        check(create_valid_image(file.text()), "vmdk creates image for primary GT repair");
        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK &&
                  write_bytes(&io, 0U, pattern.data(), pattern.size()),
            "vmdk writes data for primary GT repair");
        img_instance_close(&io);
        check(read_u32_file(file.text(), kPrimaryGt) == 128U &&
                  read_u32_file(file.text(), kRedundantGt) == 128U,
            "vmdk baseline GTE for primary GT repair");
        check(patch_u32(file.text(), kPrimaryGt, 129U),
            "vmdk corrupts primary GT GTE");
        {
            const std::vector<std::uint8_t> before = snapshot_file_bytes(file.text());
            img_open_result open_result{};

            check(open_vmdk_result(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io, &open_result) ==
                      IMG_STATUS_LAYOUT_ERROR &&
                  open_result.image_state == IMG_IMAGE_STATE_REPAIRABLE,
                "vmdk plain open reports repairable corrupt primary GT");
            check(snapshot_file_bytes(file.text()) == before,
                "vmdk plain open leaves corrupt primary GT unchanged");
        }
        check(open_vmdk(
                  file.text(),
                  IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                  0U,
                  &io) == IMG_STATUS_OK &&
                  read_bytes(&io, 0U, pattern.size()) == pattern,
            "vmdk SAFE_REPAIR repairs corrupt primary GT");
        img_instance_close(&io);
        check(read_u32_file(file.text(), kPrimaryGt) == 128U,
            "vmdk repaired primary GT copies redundant GT");
        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
            "vmdk repaired primary GT reopens without repair");
        img_instance_close(&io);
    }

    {
        TempFile file("vmdk-repair-redundant-gt", ".vmdk");
        img_instance io{};
        vmdk_repair_result result{};
        const std::vector<std::uint8_t> pattern = make_pattern(0x74U, 4096U);

        check(create_valid_image(file.text()), "vmdk creates image for redundant GT repair");
        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK &&
                  write_bytes(&io, 0U, pattern.data(), pattern.size()),
            "vmdk writes data for redundant GT repair");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk flushes data for redundant GT repair");
        check(patch_u32(file.text(), kRedundantGt, 129U),
            "vmdk corrupts redundant GT GTE");
        check(vmdk_file_check_and_repair(&io, 0U, &result) == IMG_STATUS_LAYOUT_ERROR,
            "vmdk internal check detects corrupt redundant GT");
        check(vmdk_file_check_and_repair(&io, VMDK_REPAIR_SAFE, &result) == IMG_STATUS_OK &&
                  result.checked_extents == 1U &&
                  result.repaired_gd_copies == 0U &&
                  result.repaired_gt_copies == 1U &&
                  result.allocated_grains == 1U,
            "vmdk internal safe repair repairs redundant GT");
        check(read_bytes(&io, 0U, pattern.size()) == pattern,
            "vmdk internal repaired redundant GT reads data");
        img_instance_close(&io);
        check(read_u32_file(file.text(), kRedundantGt) == 128U,
            "vmdk repaired redundant GT copies primary GT");
        {
            img_open_result open_result{};

            check(patch_u32(file.text(), kRedundantGt, 129U),
                "vmdk corrupts redundant GT GTE again");
            const std::vector<std::uint8_t> corrupt_bytes = snapshot_file_bytes(file.text());
            check(open_vmdk_result(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io, &open_result) ==
                      IMG_STATUS_LAYOUT_ERROR &&
                  open_result.image_state == IMG_IMAGE_STATE_REPAIRABLE,
                "vmdk plain open reports repairable corrupt redundant GT");
            check(snapshot_file_bytes(file.text()) == corrupt_bytes,
                "vmdk plain open leaves corrupt redundant GT unchanged");
            check(open_vmdk_result(
                      file.text(),
                      IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY |
                          IMG_OPEN_FLAG_SAFE_REPAIR,
                      0U,
                      &io,
                      &open_result) == IMG_STATUS_UNSUPPORTED &&
                      open_result.image_state == IMG_IMAGE_STATE_REPAIRABLE,
                "vmdk read-only SAFE_REPAIR reports repairable redundant GT");
            check(snapshot_file_bytes(file.text()) == corrupt_bytes,
                "vmdk read-only SAFE_REPAIR leaves corrupt redundant GT unchanged");
        }
        check(open_vmdk(
                  file.text(),
                  IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                  0U,
                  &io) == IMG_STATUS_OK,
            "vmdk SAFE_REPAIR repairs corrupt redundant GT");
        img_instance_close(&io);
        check(read_u32_file(file.text(), kRedundantGt) == 128U,
            "vmdk SAFE_REPAIR restores redundant GT");
        check(open_vmdk(
                  file.text(),
                  IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                  0U,
                  &io) == IMG_STATUS_OK,
            "vmdk SAFE_REPAIR accepts already repaired redundant GT");
        img_instance_close(&io);
    }

    {
        TempFile file("vmdk-repair-both-gd", ".vmdk");
        img_instance io{};

        check(create_valid_image(file.text()), "vmdk creates image for both GD corrupt test");
        check(patch_u32(file.text(), kPrimaryGd, 0U) &&
                  patch_u32(file.text(), kRedundantGd, 0U),
            "vmdk corrupts both GD copies");
        const std::vector<std::uint8_t> before = snapshot_file_bytes(file.text());

        check(open_vmdk(
                  file.text(),
                  IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                  0U,
                  &io) == IMG_STATUS_LAYOUT_ERROR,
            "vmdk SAFE_REPAIR rejects both GD copies corrupt");
        check(snapshot_file_bytes(file.text()) == before,
            "vmdk failed both-GD repair leaves file unchanged");
        check(open_vmdk(
                  file.text(),
                  IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY |
                      IMG_OPEN_FLAG_SAFE_REPAIR,
                  0U,
                  &io) == IMG_STATUS_LAYOUT_ERROR,
            "vmdk read-only SAFE_REPAIR rejects both GD copies corrupt");
        check(snapshot_file_bytes(file.text()) == before,
            "vmdk read-only failed repair leaves file unchanged");
    }

    {
        TempFile file("vmdk-repair-both-gt", ".vmdk");
        img_instance io{};
        const std::vector<std::uint8_t> pattern = make_pattern(0x85U, 4096U);

        check(create_valid_image(file.text()), "vmdk creates image for both GT corrupt test");
        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK &&
                  write_bytes(&io, 0U, pattern.data(), pattern.size()),
            "vmdk writes data for both GT corrupt test");
        img_instance_close(&io);
        check(patch_u32(file.text(), kPrimaryGt, 129U) &&
                  patch_u32(file.text(), kRedundantGt, 129U),
            "vmdk corrupts both GT copies");
        const std::vector<std::uint8_t> before = snapshot_file_bytes(file.text());

        check(open_vmdk(
                  file.text(),
                  IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                  0U,
                  &io) == IMG_STATUS_LAYOUT_ERROR,
            "vmdk SAFE_REPAIR rejects both GT copies corrupt");
        check(snapshot_file_bytes(file.text()) == before,
            "vmdk failed both-GT repair leaves file unchanged");
    }

    {
        TempFile file("vmdk-repair-conflict", ".vmdk");
        img_instance io{};
        const std::vector<std::uint8_t> pattern = make_pattern(0x96U, 4096U);

        check(create_valid_image(file.text()), "vmdk creates image for GT conflict test");
        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK &&
                  write_bytes(&io, 0U, pattern.data(), pattern.size()),
            "vmdk writes data for GT conflict test");
        img_instance_close(&io);
        check(resize_file(file.text(), 384U * kSector),
            "vmdk extends host for alternate valid GTE");
        check(patch_u32(file.text(), kPrimaryGt, 256U),
            "vmdk patches primary GT to another valid GTE");
        const std::vector<std::uint8_t> before = snapshot_file_bytes(file.text());

        {
            img_open_result open_result{};

            check(open_vmdk_result(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io, &open_result) ==
                      IMG_STATUS_LAYOUT_ERROR &&
                  open_result.image_state == IMG_IMAGE_STATE_UNREPAIRABLE,
                "vmdk plain open rejects conflicting GT copies as unrepatriable");
            check(snapshot_file_bytes(file.text()) == before,
                "vmdk conflicting GT plain open leaves file unchanged");
        }
        check(open_vmdk(
                  file.text(),
                  IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                  0U,
                  &io) == IMG_STATUS_LAYOUT_ERROR,
            "vmdk SAFE_REPAIR rejects two valid but conflicting GT copies");
        check(snapshot_file_bytes(file.text()) == before,
            "vmdk conflicting GT repair leaves file unchanged");
    }

    {
        TempFile file("vmdk-repair-descriptor", ".vmdk");
        img_instance io{};
        std::string changed = descriptor_text("disk.vmdk");

        check(create_valid_image(file.text()), "vmdk creates image for descriptor repair test");
        changed.replace(changed.find("monolithicSparse"), 16U, "bogus");
        check(replace_descriptor(file.text(), changed), "vmdk corrupts descriptor for repair test");
        const std::vector<std::uint8_t> before = snapshot_file_bytes(file.text());

        check(open_vmdk(
                  file.text(),
                  IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                  0U,
                  &io) == IMG_STATUS_UNSUPPORTED,
            "vmdk SAFE_REPAIR does not guess-repair descriptor");
        check(snapshot_file_bytes(file.text()) == before,
            "vmdk descriptor repair failure leaves file unchanged");
    }

    {
        TempFile file("vmdk-repair-header", ".vmdk");
        img_instance io{};

        check(create_valid_image(file.text()), "vmdk creates image for header repair test");
        check(patch_header_u32(file.text(), VMDK_HEADER_OFFSET_FLAGS, 0x10001U),
            "vmdk corrupts header flags for repair test");
        const std::vector<std::uint8_t> before = snapshot_file_bytes(file.text());

        check(open_vmdk(
                  file.text(),
                  IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                  0U,
                  &io) == IMG_STATUS_UNSUPPORTED,
            "vmdk SAFE_REPAIR rejects unsupported header flags");
        check(snapshot_file_bytes(file.text()) == before,
            "vmdk header repair failure leaves file unchanged");
        check(patch_header_u32(file.text(), VMDK_HEADER_OFFSET_FLAGS, 3U) &&
                  patch_header_u32(file.text(), VMDK_HEADER_OFFSET_VERSION, 4U),
            "vmdk corrupts header version for repair test");
        const std::vector<std::uint8_t> before_version = snapshot_file_bytes(file.text());

        check(open_vmdk(
                  file.text(),
                  IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                  0U,
                  &io) == IMG_STATUS_LAYOUT_ERROR,
            "vmdk SAFE_REPAIR rejects bad header version");
        check(snapshot_file_bytes(file.text()) == before_version,
            "vmdk bad header version repair failure leaves file unchanged");
    }

    {
        TempFile file("vmdk-repair-truncated", ".vmdk");
        img_instance io{};
        const std::vector<std::uint8_t> pattern = make_pattern(0xa7U, 4096U);

        check(create_valid_image(file.text()), "vmdk creates image for truncated repair test");
        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK &&
                  write_bytes(&io, 0U, pattern.data(), pattern.size()),
            "vmdk writes data for truncated repair test");
        img_instance_close(&io);
        check(resize_file(file.text(), 192U * kSector),
            "vmdk truncates allocated grain for repair test");
        const std::vector<std::uint8_t> before = snapshot_file_bytes(file.text());

        check(open_vmdk(
                  file.text(),
                  IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                  0U,
                  &io) == IMG_STATUS_LAYOUT_ERROR,
            "vmdk SAFE_REPAIR rejects truncated allocated grain");
        check(snapshot_file_bytes(file.text()) == before,
            "vmdk truncated repair failure leaves file unchanged");
    }

    {
        TempFile file("vmdk-repair-readonly", ".vmdk");
        img_instance io{};

        check(create_valid_image(file.text()), "vmdk creates image for read-only repair test");
        check(patch_u32(file.text(), kPrimaryGd, 0U),
            "vmdk corrupts primary GD for read-only repair test");
        const std::vector<std::uint8_t> before = snapshot_file_bytes(file.text());

        check(open_vmdk(
                  file.text(),
                  IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY |
                      IMG_OPEN_FLAG_SAFE_REPAIR,
                  0U,
                  &io) == IMG_STATUS_UNSUPPORTED,
            "vmdk read-only SAFE_REPAIR reports UNSUPPORTED for repairable damage");
        check(snapshot_file_bytes(file.text()) == before,
            "vmdk read-only SAFE_REPAIR leaves file unchanged");
    }

    {
        TempFile file("vmdk-repair-multi-gt", ".vmdk");
        img_instance io{};
        constexpr std::uint64_t kSize = 64ULL * 1024ULL * 1024ULL;
        constexpr std::uint64_t kPrimaryGt0 = 31U * kSector;
        constexpr std::uint64_t kPrimaryGt1 = 35U * kSector;
        constexpr std::uint64_t kRedundantGt1 = 26U * kSector;
        const std::vector<std::uint8_t> pattern0 = make_pattern(0xb1U, 4096U);
        const std::vector<std::uint8_t> pattern1 = make_pattern(0xc2U, 4096U);
        const std::uint64_t second_gt_offset = 512ULL * kGrainBytes;

        check(open_vmdk(file.text(), IMG_OPEN_FLAG_MUST_CREATE, kSize, &io) == IMG_STATUS_OK,
            "vmdk creates 64 MiB image for multi-GT repair");
        check(write_bytes(&io, 0U, pattern0.data(), pattern0.size()) &&
                  write_bytes(&io, second_gt_offset, pattern1.data(), pattern1.size()),
            "vmdk writes data in both GTs");
        img_instance_close(&io);
        check(read_u32_file(file.text(), kPrimaryGt1) == 256U &&
                  read_u32_file(file.text(), kRedundantGt1) == 256U,
            "vmdk baseline second GT GTE");
        const std::vector<std::uint8_t> all_before = snapshot_file_bytes(file.text());
        const std::vector<std::uint8_t> primary_gt0_before(
            all_before.begin() + static_cast<std::ptrdiff_t>(kPrimaryGt0),
            all_before.begin() + static_cast<std::ptrdiff_t>(kPrimaryGt0 + 4U * kSector));
        check(patch_u32(file.text(), kPrimaryGt1, 129U),
            "vmdk corrupts only second primary GT");
        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                  IMG_STATUS_LAYOUT_ERROR,
            "vmdk plain open rejects corrupt second primary GT");
        check(open_vmdk(
                  file.text(),
                  IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                  0U,
                  &io) == IMG_STATUS_OK &&
                  read_bytes(&io, 0U, pattern0.size()) == pattern0 &&
                  read_bytes(&io, second_gt_offset, pattern1.size()) == pattern1,
            "vmdk SAFE_REPAIR repairs single damaged GT in multi-GT image");
        img_instance_close(&io);
        check(read_u32_file(file.text(), kPrimaryGt1) == 256U,
            "vmdk repaired second primary GT GTE");
        {
            const std::vector<std::uint8_t> all = snapshot_file_bytes(file.text());
            const std::vector<std::uint8_t> primary_gt0_after(
                all.begin() + static_cast<std::ptrdiff_t>(kPrimaryGt0),
                all.begin() + static_cast<std::ptrdiff_t>(kPrimaryGt0 + 4U * kSector));

            check(primary_gt0_after == primary_gt0_before,
                "vmdk repair leaves intact primary GT untouched");
        }
        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
            "vmdk multi-GT repaired image reopens");
        img_instance_close(&io);
    }

    {
        TempDir dir("vmdk-repair-split");
        const std::string main = (dir.path() / "disk.vmdk").string();
        const std::string extent1 = (dir.path() / "disk-s001.vmdk").string();
        const std::string extent2 = (dir.path() / "disk-s002.vmdk").string();
        img_instance io{};
        const std::vector<std::uint8_t> pattern = make_pattern(0xd3U, 200U);
        const std::uint64_t cross_offset = 512ULL * 1024ULL - 100ULL;

        check(open_vmdk_options(
                  main,
                  IMG_OPEN_FLAG_MUST_CREATE,
                  VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_SPARSE,
                  kSmallSize,
                  512ULL * 1024ULL,
                  &io) == IMG_STATUS_OK,
            "vmdk creates split sparse image for repair");
        check(write_bytes(&io, cross_offset, pattern.data(), pattern.size()),
            "vmdk writes across split extents for repair");
        img_instance_close(&io);
        const std::vector<std::uint8_t> extent1_before = snapshot_file_bytes(extent1);

        check(patch_u32(extent2, 6U * kSector, 0U),
            "vmdk corrupts second extent primary GD");
        check(open_vmdk(main, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_LAYOUT_ERROR,
            "vmdk plain open rejects corrupt split extent GD");
        check(open_vmdk(
                  main,
                  IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                  0U,
                  &io) == IMG_STATUS_OK &&
                  read_bytes(&io, cross_offset, pattern.size()) == pattern,
            "vmdk SAFE_REPAIR repairs split extent GD");
        img_instance_close(&io);
        check(read_u32_file(extent2, 6U * kSector) == 2U,
            "vmdk split extent GD repaired from redundant copy");
        check(snapshot_file_bytes(extent1) == extent1_before,
            "vmdk split repair leaves intact extent unchanged");
    }

    {
        TempDir dir("vmdk-repair-missing-extent");
        const std::string main = (dir.path() / "disk.vmdk").string();
        const std::string extent2 = (dir.path() / "disk-s002.vmdk").string();
        img_instance io{};

        check(open_vmdk_options(
                  main,
                  IMG_OPEN_FLAG_MUST_CREATE,
                  VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_SPARSE,
                  kSmallSize,
                  512ULL * 1024ULL,
                  &io) == IMG_STATUS_OK,
            "vmdk creates split sparse image for missing extent test");
        img_instance_close(&io);
        check(std::filesystem::remove(extent2), "vmdk removes second split extent");
        const std::vector<std::uint8_t> main_before = snapshot_file_bytes(main);

        check(open_vmdk(
                  main,
                  IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                  0U,
                  &io) == IMG_STATUS_NOT_FOUND,
            "vmdk SAFE_REPAIR reports NOT_FOUND for missing extent");
        check(snapshot_file_bytes(main) == main_before,
            "vmdk missing extent repair leaves descriptor unchanged");
    }

    {
        TempDir dir("vmdk-repair-child");
        const std::string base = (dir.path() / "base.vmdk").string();
        const std::string child = (dir.path() / "child.vmdk").string();
        img_instance io{};
        const std::vector<std::uint8_t> base_pattern =
            make_pattern(0x31U, static_cast<std::size_t>(kSmallSize));
        const std::vector<std::uint8_t> child_patch = make_pattern(0xe4U, 37U);

        check(open_vmdk(base, IMG_OPEN_FLAG_MUST_CREATE, kSmallSize, &io) == IMG_STATUS_OK &&
                  write_bytes(&io, 0U, base_pattern.data(), base_pattern.size()),
            "vmdk writes base for child repair test");
        img_instance_close(&io);
        const std::vector<std::uint8_t> base_before = snapshot_file_bytes(base);

        check(create_child_image(child, base, kSmallSize, VMDK_PARENT_LINK_QEMU_VMWARE, &io) ==
                  IMG_STATUS_OK,
            "vmdk creates child for repair test");
        check(write_bytes(&io, 2U * kGrainBytes, child_patch.data(), child_patch.size()),
            "vmdk writes child data for repair test");
        img_instance_close(&io);
        check(patch_u32(child, 21U * kSector, 0U),
            "vmdk corrupts child redundant GD");
        check(open_vmdk(
                  child,
                  IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                  0U,
                  &io) == IMG_STATUS_OK,
            "vmdk SAFE_REPAIR repairs child metadata");
        {
            const std::vector<std::uint8_t> first = read_bytes(&io, 0U, 4096U);
            const std::vector<std::uint8_t> patched =
                read_bytes(&io, 2U * kGrainBytes, child_patch.size());

            check(first == std::vector<std::uint8_t>(
                               base_pattern.begin(), base_pattern.begin() + 4096),
                "vmdk repaired child still reads parent data");
            check(patched == child_patch, "vmdk repaired child still reads child data");
        }
        img_instance_close(&io);
        check(snapshot_file_bytes(base) == base_before,
            "vmdk child repair leaves parent file unchanged");

        check(patch_u32(base, 26U * kSector, 0U),
            "vmdk corrupts parent primary GD");
        const std::vector<std::uint8_t> base_broken = snapshot_file_bytes(base);
        const std::vector<std::uint8_t> child_before = snapshot_file_bytes(child);

        check(open_vmdk(
                  child,
                  IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                  0U,
                  &io) == IMG_STATUS_LAYOUT_ERROR,
            "vmdk child SAFE_REPAIR fails on broken parent chain");
        check(snapshot_file_bytes(base) == base_broken &&
                  snapshot_file_bytes(child) == child_before,
            "vmdk broken parent chain leaves parent and child unchanged");
    }
}

void test_open_result_matrix()
{
    TempFile clean("vmdk-result-clean", ".vmdk");
    TempFile missing("vmdk-result-create", ".vmdk");
    TempFile repairable("vmdk-result-repairable", ".vmdk");
    TempFile unrepairable("vmdk-result-unrepairable", ".vmdk");
    img_instance io{};
    img_open_result result{};

    check(
        open_vmdk_result(
            clean.text(),
            IMG_OPEN_FLAG_MUST_CREATE,
            kSmallSize,
            &io,
            &result) == IMG_STATUS_OK &&
            result.image_state == IMG_IMAGE_STATE_CLEAN,
        "vmdk create reports clean");
    img_instance_close(&io);
    check(
        open_vmdk_result(clean.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io, &result) ==
                IMG_STATUS_OK &&
            result.image_state == IMG_IMAGE_STATE_CLEAN,
        "vmdk clean open reports clean");
    img_instance_close(&io);
    check(
        open_vmdk_result(
            clean.text(),
            IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
            0U,
            &io,
            &result) == IMG_STATUS_OK &&
            result.image_state == IMG_IMAGE_STATE_CLEAN,
        "vmdk writable SAFE_REPAIR on clean image reports clean");
    img_instance_close(&io);
    check(
        open_vmdk_result(
            clean.text(),
            IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY |
                IMG_OPEN_FLAG_SAFE_REPAIR,
            0U,
            &io,
            &result) == IMG_STATUS_OK &&
            result.image_state == IMG_IMAGE_STATE_CLEAN,
        "vmdk read-only SAFE_REPAIR on clean image reports clean");
    check(byteio_write_at(&io.io, 0U, "x", 1U) == BYTEIO_STATUS_READ_ONLY,
        "vmdk read-only SAFE_REPAIR still rejects writes");
    img_instance_close(&io);
    check(
        open_vmdk_result(
            clean.text(),
            IMG_OPEN_FLAG_MUST_CREATE | IMG_OPEN_FLAG_SAFE_REPAIR,
            kSmallSize,
            &io,
            &result) == IMG_STATUS_UNSUPPORTED &&
            result.image_state == IMG_IMAGE_STATE_UNKNOWN,
        "vmdk MUST_CREATE with SAFE_REPAIR rejects existing file");
    check(
        open_vmdk_result(
            missing.text(),
            IMG_OPEN_FLAG_MUST_CREATE | IMG_OPEN_FLAG_SAFE_REPAIR,
            kSmallSize,
            &io,
            &result) == IMG_STATUS_UNSUPPORTED &&
            result.image_state == IMG_IMAGE_STATE_UNKNOWN,
        "vmdk MUST_CREATE with SAFE_REPAIR returns unsupported");
    check(!std::filesystem::exists(missing.path()),
        "vmdk MUST_CREATE with SAFE_REPAIR creates no file");
    check(
        open_vmdk_result(missing.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io, &result) ==
                IMG_STATUS_NOT_FOUND &&
            result.image_state == IMG_IMAGE_STATE_UNKNOWN,
        "vmdk missing file reports unknown");

    check(create_valid_image(repairable.text()), "vmdk creates repairable matrix image");
    {
        constexpr std::uint64_t kPrimaryGd = 26U * kSector;

        check(patch_u32(repairable.text(), kPrimaryGd, 0U),
            "vmdk corrupts primary GD for result matrix");
        const std::vector<std::uint8_t> corrupt_bytes = snapshot_file_bytes(repairable.text());
        check(
            open_vmdk_result(repairable.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io, &result) ==
                    IMG_STATUS_LAYOUT_ERROR &&
                result.image_state == IMG_IMAGE_STATE_REPAIRABLE,
            "vmdk repairable plain open reports repairable");
        check(snapshot_file_bytes(repairable.text()) == corrupt_bytes,
            "vmdk repairable plain open leaves file unchanged");
        check(
            open_vmdk_result(
                repairable.text(),
                IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY |
                    IMG_OPEN_FLAG_SAFE_REPAIR,
                0U,
                &io,
                &result) == IMG_STATUS_UNSUPPORTED &&
                result.image_state == IMG_IMAGE_STATE_REPAIRABLE,
            "vmdk read-only SAFE_REPAIR reports repairable");
        check(snapshot_file_bytes(repairable.text()) == corrupt_bytes,
            "vmdk read-only SAFE_REPAIR leaves repairable file unchanged");
        check(
            open_vmdk_result(
                repairable.text(),
                IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                0U,
                &io,
                &result) == IMG_STATUS_OK &&
                result.image_state == IMG_IMAGE_STATE_CLEAN,
            "vmdk writable SAFE_REPAIR repairs to clean");
        img_instance_close(&io);
        check(
            open_vmdk_result(repairable.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io, &result) ==
                    IMG_STATUS_OK &&
                result.image_state == IMG_IMAGE_STATE_CLEAN,
            "vmdk repaired matrix image reopens clean");
        img_instance_close(&io);
    }

    check(create_valid_image(unrepairable.text()), "vmdk creates unrepairable matrix image");
    {
        constexpr std::uint64_t kPrimaryGd = 26U * kSector;
        constexpr std::uint64_t kRedundantGd = 21U * kSector;

        check(patch_u32(unrepairable.text(), kPrimaryGd, 0U) &&
                  patch_u32(unrepairable.text(), kRedundantGd, 0U),
            "vmdk corrupts both GD copies for result matrix");
        const std::vector<std::uint8_t> before = snapshot_file_bytes(unrepairable.text());
        check(
            open_vmdk_result(
                unrepairable.text(),
                IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                0U,
                &io,
                &result) == IMG_STATUS_LAYOUT_ERROR &&
                result.image_state == IMG_IMAGE_STATE_UNREPAIRABLE,
            "vmdk unrepairable image reports unrepatriable with SAFE_REPAIR");
        check(snapshot_file_bytes(unrepairable.text()) == before,
            "vmdk unrepairable SAFE_REPAIR leaves file unchanged");
    }
}

void test_zeroed_grain()
{
    constexpr std::uint64_t kPrimaryGt = 27U * kSector;
    constexpr std::uint64_t kRedundantGt = 22U * kSector;

    {
        TempFile file("vmdk-zeroed-base", ".vmdk");
        img_instance io{};
        vmdk_file_info info{};
        const std::vector<std::uint8_t> pattern = make_pattern(0x17U, 4096U);
        const std::vector<std::uint8_t> zeros(static_cast<std::size_t>(kGrainBytes), 0U);

        check(open_vmdk_options_zeroed(
                  file.text(),
                  IMG_OPEN_FLAG_MUST_CREATE,
                  VMDK_SUBFORMAT_MONOLITHIC_SPARSE,
                  kSmallSize,
                  1U,
                  &io) == IMG_STATUS_OK,
            "vmdk creates zeroed-grain image via internal option");
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.sparse_version == 2U && info.sparse_flags == 7U,
            "vmdk zeroed-grain header version 2 flags 7");
        check(read_u32_file(file.text(), VMDK_HEADER_OFFSET_VERSION) == 2U &&
                  read_u32_file(file.text(), VMDK_HEADER_OFFSET_FLAGS) == 7U,
            "vmdk zeroed-grain raw header fields");
        check(write_bytes(&io, 0U, pattern.data(), pattern.size()),
            "vmdk zeroed-grain writes allocated grain 0");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk zeroed-grain flushes grain 0");
        check(file_size_of(file.text()) == 256U * kSector &&
                  read_u32_file(file.text(), kPrimaryGt) == 128U &&
                  read_u32_file(file.text(), kRedundantGt) == 128U,
            "vmdk zeroed-grain allocates grain 0 normally");
        check(write_bytes(&io, kGrainBytes, zeros.data(), zeros.size()),
            "vmdk zeroed-grain writes full zero grain 1");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk zeroed-grain flushes zero grain 1");
        check(file_size_of(file.text()) == 256U * kSector,
            "vmdk zeroed-grain full zero write does not grow file");
        check(read_u32_file(file.text(), kPrimaryGt + 4U) == 1U &&
                  read_u32_file(file.text(), kRedundantGt + 4U) == 1U,
            "vmdk zeroed-grain full zero write stores GTE=1");
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.allocated_grains == 1U,
            "vmdk zeroed-grain full zero write does not allocate");
        check(all_equal(read_bytes(&io, kGrainBytes, 4096U), 0U),
            "vmdk zeroed-grain GTE=1 reads zero");
        check(byteio_fill_range(&io.io, 2U * kGrainBytes, kGrainBytes, 0U) == BYTEIO_STATUS_OK &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk zeroed-grain full zero fill grain 2");
        check(file_size_of(file.text()) == 256U * kSector &&
                  read_u32_file(file.text(), kPrimaryGt + 8U) == 1U,
            "vmdk zeroed-grain full zero fill stores GTE=1 without allocation");
        check(byteio_fill_range(&io.io, kGrainBytes + 100U, 37U, 0U) == BYTEIO_STATUS_OK &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK &&
                  read_u32_file(file.text(), kPrimaryGt + 4U) == 1U &&
                  file_size_of(file.text()) == 256U * kSector,
            "vmdk zeroed-grain partial zero fill keeps GTE=1");
        {
            const std::vector<std::uint8_t> patch = make_pattern(0x28U, 37U);

            check(write_bytes(&io, kGrainBytes + 100U, patch.data(), patch.size()) &&
                      byteio_flush(&io.io) == BYTEIO_STATUS_OK,
                "vmdk zeroed-grain partial write to GTE=1 allocates");
            check(read_u32_file(file.text(), kPrimaryGt + 4U) == 256U &&
                      file_size_of(file.text()) == 384U * kSector,
                "vmdk zeroed-grain partial write replaces GTE=1 with grain");
            {
                const std::vector<std::uint8_t> grain =
                    read_bytes(&io, kGrainBytes, static_cast<std::size_t>(kGrainBytes));

                check(grain.size() == static_cast<std::size_t>(kGrainBytes) &&
                          all_equal(
                              std::vector<std::uint8_t>(grain.begin(), grain.begin() + 100),
                              0U) &&
                          std::equal(
                              patch.begin(),
                              patch.end(),
                              grain.begin() + 100) &&
                          all_equal(
                              std::vector<std::uint8_t>(grain.begin() + 137, grain.end()),
                              0U),
                    "vmdk zeroed-grain partial write keeps zero base");
            }
        }
        check(write_bytes(&io, 0U, zeros.data(), zeros.size()),
            "vmdk zeroed-grain full zero write over allocated grain");
        check(all_equal(read_bytes(&io, 0U, 4096U), 0U),
            "vmdk zeroed-grain allocated grain zeroed in place");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk zeroed-grain flush");
        img_instance_close(&io);

        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
            "vmdk zeroed-grain image reopens via public open");
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.sparse_version == 2U && info.sparse_flags == 7U,
            "vmdk reopened zeroed-grain info");
        check(all_equal(read_bytes(&io, 2U * kGrainBytes, 4096U), 0U),
            "vmdk reopened zeroed-grain GTE=1 reads zero");
        img_instance_close(&io);
    }

    {
        TempFile file("vmdk-zeroed-external", ".vmdk");
        img_instance io{};
        vmdk_file_info info{};
        constexpr std::uint64_t kFileSize = 128U * kSector;
        std::vector<std::uint8_t> raw(kFileSize, 0U);
        const std::string filename =
            std::filesystem::path(file.text()).filename().string();
        const std::string descriptor =
            "# Disk DescriptorFile\n"
            "version=1\n"
            "CID=00000002\n"
            "parentCID=ffffffff\n"
            "createType=\"monolithicSparse\"\n"
            "RW 2048 SPARSE \"" + filename + "\"\n";
        auto put32 = [&](std::size_t offset, std::uint32_t value) {
            raw[offset + 0U] = static_cast<unsigned char>(value & 0xffU);
            raw[offset + 1U] = static_cast<unsigned char>((value >> 8U) & 0xffU);
            raw[offset + 2U] = static_cast<unsigned char>((value >> 16U) & 0xffU);
            raw[offset + 3U] = static_cast<unsigned char>((value >> 24U) & 0xffU);
        };
        auto put64 = [&](std::size_t offset, std::uint64_t value) {
            for (std::size_t i = 0U; i < 8U; ++i) {
                raw[offset + i] = static_cast<unsigned char>((value >> (8U * i)) & 0xffU);
            }
        };

        std::memcpy(raw.data(), "KDMV", 4U);
        put32(4U, 2U);
        put32(8U, 7U);
        put64(12U, 2048U);
        put64(20U, 128U);
        put64(28U, 1U);
        put64(36U, 20U);
        put32(44U, 512U);
        put64(48U, 21U);
        put64(56U, 26U);
        put64(64U, 128U);
        std::memcpy(raw.data() + kSector, descriptor.data(), descriptor.size());
        put32(21U * kSector, 22U);
        put32(26U * kSector, 27U);
        put32(22U * kSector, 1U);
        put32(27U * kSector, 1U);
        check(write_binary_file(file.text(), raw),
            "vmdk writes external zeroed-grain sample");

        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
            "vmdk opens external zeroed-grain sample with GTE=1");
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.sparse_version == 2U && info.sparse_flags == 7U &&
                  info.allocated_grains == 0U,
            "vmdk external zeroed-grain sample info");
        check(all_equal(read_bytes(&io, 0U, 4096U), 0U),
            "vmdk external zeroed-grain GTE=1 reads zero");
        {
            const std::vector<std::uint8_t> patch = make_pattern(0x39U, 10U);

            check(write_bytes(&io, 100U, patch.data(), patch.size()) &&
                      byteio_flush(&io.io) == BYTEIO_STATUS_OK,
                "vmdk external zeroed-grain partial write allocates");
            check(read_u32_file(file.text(), kPrimaryGt) == 128U &&
                      file_size_of(file.text()) == 256U * kSector,
                "vmdk external zeroed-grain partial write allocates grain");
            {
                const std::vector<std::uint8_t> grain =
                    read_bytes(&io, 0U, static_cast<std::size_t>(kGrainBytes));

                check(grain.size() == static_cast<std::size_t>(kGrainBytes) &&
                          all_equal(
                              std::vector<std::uint8_t>(grain.begin(), grain.begin() + 100),
                              0U) &&
                          std::equal(
                              patch.begin(),
                              patch.end(),
                              grain.begin() + 100) &&
                          all_equal(
                              std::vector<std::uint8_t>(grain.begin() + 110, grain.end()),
                              0U),
                    "vmdk external zeroed-grain partial write zero base");
            }
        }
        img_instance_close(&io);
    }

    {
        TempDir dir("vmdk-zeroed-child");
        const std::string base = (dir.path() / "base.vmdk").string();
        const std::string child = (dir.path() / "child.vmdk").string();
        img_instance io{};
        vmdk_open_options options{};
        const std::vector<std::uint8_t> base_pattern =
            make_pattern(0x4aU, static_cast<std::size_t>(kSmallSize));
        const std::vector<std::uint8_t> zeros(static_cast<std::size_t>(kGrainBytes), 0U);
        const std::vector<std::uint8_t> patch = make_pattern(0x5bU, 37U);

        check(open_vmdk(base, IMG_OPEN_FLAG_MUST_CREATE, kSmallSize, &io) == IMG_STATUS_OK &&
                  write_bytes(&io, 0U, base_pattern.data(), base_pattern.size()),
            "vmdk writes non-zeroed base for zeroed child");
        img_instance_close(&io);
        const std::vector<std::uint8_t> base_before = snapshot_file_bytes(base);

        options.subformat = VMDK_SUBFORMAT_MONOLITHIC_SPARSE;
        options.create_size_bytes = 0U;
        options.create_parent_path = base.c_str();
        options.create_parent_link_type = VMDK_PARENT_LINK_QEMU_VMWARE;
        options.zeroed_grain = 1U;
        check(vmdk_open_with_options(
                  child.c_str(),
                  IMG_OPEN_FLAG_MUST_CREATE,
                  &options,
                  &io) == IMG_STATUS_OK,
            "vmdk creates zeroed-grain child");
        check(read_u32_file(child, VMDK_HEADER_OFFSET_VERSION) == 2U &&
                  read_u32_file(child, VMDK_HEADER_OFFSET_FLAGS) == 7U,
            "vmdk zeroed-grain child header version 2 flags 7");
        check(read_bytes(&io, 0U, 4096U) ==
                  std::vector<std::uint8_t>(
                      base_pattern.begin(), base_pattern.begin() + 4096),
            "vmdk zeroed-grain child GTE=0 reads parent");
        check(write_bytes(&io, 0U, zeros.data(), zeros.size()) &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk zeroed-grain child full zero write over parent grain");
        check(read_u32_file(child, kPrimaryGt) == 1U &&
                  read_u32_file(child, kRedundantGt) == 1U &&
                  file_size_of(child) == 128U * kSector,
            "vmdk zeroed-grain child full zero write stores GTE=1 without allocation");
        check(all_equal(read_bytes(&io, 0U, 4096U), 0U),
            "vmdk zeroed-grain child GTE=1 does not fall back to parent");
        check(write_bytes(&io, 100U, patch.data(), patch.size()) &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk zeroed-grain child partial write over GTE=1");
        check(read_u32_file(child, kPrimaryGt) == 128U &&
                  file_size_of(child) == 256U * kSector,
            "vmdk zeroed-grain child partial write allocates grain");
        {
            const std::vector<std::uint8_t> grain =
                read_bytes(&io, 0U, static_cast<std::size_t>(kGrainBytes));

            check(grain.size() == static_cast<std::size_t>(kGrainBytes) &&
                      all_equal(
                          std::vector<std::uint8_t>(grain.begin(), grain.begin() + 100),
                          0U) &&
                      std::equal(patch.begin(), patch.end(), grain.begin() + 100) &&
                      all_equal(
                          std::vector<std::uint8_t>(grain.begin() + 137, grain.end()),
                          0U),
                "vmdk zeroed-grain child partial write does not copy parent");
        }
        check(write_bytes(&io, kGrainBytes, zeros.data(), zeros.size()) &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk zeroed-grain child full zero write grain 1");
        check(read_u32_file(child, kPrimaryGt + 4U) == 1U &&
                  all_equal(read_bytes(&io, kGrainBytes, 4096U), 0U),
            "vmdk zeroed-grain child grain 1 GTE=1 reads zero not parent");
        check(byteio_fill_range(&io.io, 2U * kGrainBytes + 100U, 37U, 0U) == BYTEIO_STATUS_OK,
            "vmdk zeroed-grain child partial zero fill over parent");
        {
            const std::vector<std::uint8_t> grain =
                read_bytes(&io, 2U * kGrainBytes, static_cast<std::size_t>(kGrainBytes));
            const std::vector<std::uint8_t> parent_grain(
                base_pattern.begin() + static_cast<std::ptrdiff_t>(2U * kGrainBytes),
                base_pattern.begin() + static_cast<std::ptrdiff_t>(3U * kGrainBytes));

            check(grain.size() == static_cast<std::size_t>(kGrainBytes) &&
                      std::equal(
                          parent_grain.begin(),
                          parent_grain.begin() + 100,
                          grain.begin()) &&
                      all_equal(
                          std::vector<std::uint8_t>(grain.begin() + 100, grain.begin() + 137),
                          0U) &&
                      std::equal(
                          parent_grain.begin() + 137,
                          parent_grain.end(),
                          grain.begin() + 137),
                "vmdk zeroed-grain child partial zero fill keeps parent rest");
        }
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk zeroed-grain child flush");
        img_instance_close(&io);
        check(snapshot_file_bytes(base) == base_before,
            "vmdk zeroed-grain child leaves parent unchanged");
        check(open_vmdk(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
            "vmdk zeroed-grain child reopens");
        {
            const std::vector<std::uint8_t> grain0 =
                read_bytes(&io, 0U, static_cast<std::size_t>(kGrainBytes));

            check(grain0.size() == static_cast<std::size_t>(kGrainBytes) &&
                      all_equal(
                          std::vector<std::uint8_t>(grain0.begin(), grain0.begin() + 100),
                          0U) &&
                      std::equal(patch.begin(), patch.end(), grain0.begin() + 100) &&
                      all_equal(
                          std::vector<std::uint8_t>(grain0.begin() + 137, grain0.end()),
                          0U) &&
                      all_equal(read_bytes(&io, kGrainBytes, 4096U), 0U),
                "vmdk zeroed-grain child reopens and keeps explicit zeros");
        }
        img_instance_close(&io);
    }

    {
        TempFile file("vmdk-zeroed-default", ".vmdk");
        img_instance io{};
        vmdk_file_info info{};
        const std::vector<std::uint8_t> zeros(static_cast<std::size_t>(kGrainBytes), 0U);

        check(create_valid_image(file.text()), "vmdk creates default image for zero write");
        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK &&
                  write_bytes(&io, 0U, zeros.data(), zeros.size()) &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk default image full zero write");
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.sparse_version == 1U && info.sparse_flags == 3U &&
                  info.allocated_grains == 1U,
            "vmdk default image zero write allocates grain");
        check(file_size_of(file.text()) == 256U * kSector &&
                  read_u32_file(file.text(), kPrimaryGt) == 128U,
            "vmdk default image zero write uses allocated GTE");
        img_instance_close(&io);
    }

    {
        TempDir dir("vmdk-zeroed-options");
        const std::string main = (dir.path() / "disk.vmdk").string();
        img_instance io{};

        check(open_vmdk_options_zeroed(
                  main,
                  IMG_OPEN_FLAG_MUST_CREATE,
                  VMDK_SUBFORMAT_MONOLITHIC_SPARSE,
                  kSmallSize,
                  2U,
                  &io) == IMG_STATUS_INVALID_ARGUMENT,
            "vmdk zeroed_grain invalid value rejected");
        check(!std::filesystem::exists(main), "vmdk invalid zeroed_grain leaves no file");
        check(open_vmdk_options_zeroed(
                  main,
                  IMG_OPEN_FLAG_MUST_CREATE,
                  VMDK_SUBFORMAT_MONOLITHIC_FLAT,
                  kSmallSize,
                  1U,
                  &io) == IMG_STATUS_INVALID_ARGUMENT,
            "vmdk zeroed_grain rejected for flat subformat");
        check(!std::filesystem::exists(main), "vmdk flat zeroed_grain leaves no file");
    }

    {
        TempFile file("vmdk-zeroed-version2-noflag", ".vmdk");
        img_instance io{};

        check(create_valid_image(file.text()), "vmdk creates image for version2 GTE=1 test");
        check(patch_header_u32(file.text(), VMDK_HEADER_OFFSET_VERSION, 2U) &&
                  patch_u32(file.text(), kPrimaryGt, 1U) &&
                  patch_u32(file.text(), kRedundantGt, 1U),
            "vmdk patches version 2 without zeroed flag and GTE=1");
        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                  IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects GTE=1 without zeroed-grain flag");
    }

    {
        TempDir dir("vmdk-zeroed-split");
        const std::string main = (dir.path() / "disk.vmdk").string();
        const std::string extent1 = (dir.path() / "disk-s001.vmdk").string();
        const std::string extent2 = (dir.path() / "disk-s002.vmdk").string();
        img_instance io{};
        const std::vector<std::uint8_t> zeros(static_cast<std::size_t>(kGrainBytes), 0U);

        {
            vmdk_open_options options{};

            options.subformat = VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_SPARSE;
            options.create_size_bytes = kSmallSize;
            options.zeroed_grain = 1U;
            options.split_size_bytes = 512ULL * 1024ULL;
            check(vmdk_open_with_options(
                      main.c_str(),
                      IMG_OPEN_FLAG_MUST_CREATE,
                      &options,
                      &io) == IMG_STATUS_OK,
                "vmdk creates zeroed-grain split sparse image");
        }
        check(read_u32_file(extent1, VMDK_HEADER_OFFSET_VERSION) == 2U &&
                  read_u32_file(extent1, VMDK_HEADER_OFFSET_FLAGS) == 7U &&
                  read_u32_file(extent2, VMDK_HEADER_OFFSET_VERSION) == 2U &&
                  read_u32_file(extent2, VMDK_HEADER_OFFSET_FLAGS) == 7U,
            "vmdk zeroed-grain split extents use version 2 flags 7");
        check(write_bytes(&io, 512ULL * 1024ULL, zeros.data(), zeros.size()) &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk zeroed-grain split extent full zero write");
        check(read_u32_file(extent2, 7U * kSector) == 1U &&
                  file_size_of(extent2) == 128U * kSector,
            "vmdk zeroed-grain split extent stores GTE=1 without allocation");
        check(all_equal(read_bytes(&io, 512ULL * 1024ULL, 4096U), 0U),
            "vmdk zeroed-grain split extent GTE=1 reads zero");
        img_instance_close(&io);
    }
}

void test_capability_boundaries()
{
    {
        TempFile file("vmdk-capability-device", ".vmdk");
        img_instance io{};

        for (const char* type : {
                 "partitionedDevice", "vmfsRaw", "vmfsRdm", "vmfsThin",
                 "vmfsPreallocated", "vmfsEagerZeroedThick" }) {
            check(write_text_file(
                      file.text(),
                      standalone_descriptor(type, "RW 4 FLAT \"ok-flat.vmdk\" 0\n")),
                std::string("vmdk writes descriptor for ") + type);
            check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_UNSUPPORTED,
                std::string("vmdk rejects createType ") + type);
        }
        for (const char* type : { "VMFSRDM", "VMFSRAW" }) {
            check(write_text_file(
                      file.text(),
                      standalone_descriptor(
                          "twoGbMaxExtentSparse",
                          std::string("RW 4 ") + type + " \"x.vmdk\"\n")),
                std::string("vmdk writes descriptor for extent ") + type);
            check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_UNSUPPORTED,
                std::string("vmdk rejects extent type ") + type);
        }
    }
    {
        TempFile file("vmdk-capability-stream", ".vmdk");
        img_instance io{};

        check(create_valid_image(file.text()), "vmdk creates image for stream boundary test");
        check(patch_header_u32(file.text(), VMDK_HEADER_OFFSET_VERSION, 3U) &&
                  patch_header_u32(file.text(), VMDK_HEADER_OFFSET_FLAGS, 0x30000U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_UNSUPPORTED,
            "vmdk rejects streamOptimized version 3 with compressed/markers flags");
        check(patch_header_u32(file.text(), VMDK_HEADER_OFFSET_VERSION, 0U) &&
                  patch_header_u32(file.text(), VMDK_HEADER_OFFSET_FLAGS, 3U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_LAYOUT_ERROR,
            "vmdk rejects header version 0 as layout error");
        check(patch_header_u32(file.text(), VMDK_HEADER_OFFSET_VERSION, 3U) &&
                  patch_header_u32(file.text(), VMDK_HEADER_OFFSET_FLAGS, 3U) &&
                  open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
                      IMG_STATUS_UNSUPPORTED,
            "vmdk rejects uncompressed version 3 as unsupported");
    }
}

std::size_t regular_file_count(const std::filesystem::path& directory)
{
    std::size_t count = 0U;

    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        if (entry.is_regular_file()) {
            count += 1U;
        }
    }
    return count;
}

bool has_temp_file(const std::filesystem::path& directory)
{
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        if (entry.is_regular_file() &&
            entry.path().filename().string().find(".tmp") != std::string::npos) {
            return true;
        }
    }
    return false;
}

std::vector<std::uint8_t> slice_bytes(
    const std::vector<std::uint8_t>& data,
    std::size_t offset,
    std::size_t length)
{
    if ((offset > data.size()) || (length > (data.size() - offset))) {
        return {};
    }
    return std::vector<std::uint8_t>(
        data.begin() + static_cast<std::ptrdiff_t>(offset),
        data.begin() + static_cast<std::ptrdiff_t>(offset + length));
}

void test_discard_sparse_base()
{
    constexpr std::uint32_t kPrimaryGtOffset = 27U * kSector;
    constexpr std::uint32_t kRedundantGtOffset = 22U * kSector;
    const std::vector<std::uint8_t> g0 = make_pattern(0x11U, static_cast<std::size_t>(kGrainBytes));
    const std::vector<std::uint8_t> g1 = make_pattern(0x22U, static_cast<std::size_t>(kGrainBytes));
    const std::vector<std::uint8_t> partial = make_pattern(0x33U, 50U);

    {
        TempFile file("vmdk-discard-base", ".vmdk");
        img_instance io{};
        vmdk_file_info info{};

        check(open_vmdk(file.text(), IMG_OPEN_FLAG_MUST_CREATE, kSmallSize, &io) == IMG_STATUS_OK,
            "vmdk discard creates base image");
        check(write_bytes(&io, 0U, g0.data(), g0.size()) &&
                  write_bytes(&io, kGrainBytes, g1.data(), g1.size()) &&
                  write_bytes(&io, 5U * kGrainBytes + 100U, partial.data(), partial.size()) &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk discard seeds base grains");
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.allocated_grains == 3U,
            "vmdk discard base starts with three allocated grains");

        check(vmdk_file_discard_range(&io, 2U * kGrainBytes, kGrainBytes) == IMG_STATUS_OK &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk discard unallocated grain succeeds");
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.allocated_grains == 3U &&
                  all_equal(read_bytes(&io, 2U * kGrainBytes, 4096U), 0U),
            "vmdk discard unallocated grain stays unallocated and zero");
        check(read_u32_file(file.text(), kPrimaryGtOffset + 8U) == 0U,
            "vmdk discard unallocated grain keeps GTE=0");

        check(vmdk_file_discard_range(&io, 0U, kGrainBytes) == IMG_STATUS_OK &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk discard full allocated grain");
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.allocated_grains == 2U,
            "vmdk discard full grain releases allocation");
        check(read_u32_file(file.text(), kPrimaryGtOffset) == 0U &&
                  read_u32_file(file.text(), kRedundantGtOffset) == 0U,
            "vmdk discard full grain clears primary and redundant GTE");
        check(all_equal(read_bytes(&io, 0U, 4096U), 0U),
            "vmdk discard full grain reads zero");

        check(vmdk_file_discard_range(&io, kGrainBytes + 512U, 1000U) == IMG_STATUS_OK &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk discard partial allocated grain");
        check(read_u32_file(file.text(), kPrimaryGtOffset + 4U) == 256U &&
                  read_u32_file(file.text(), kRedundantGtOffset + 4U) == 256U,
            "vmdk discard partial grain keeps GTE");
        {
            const std::vector<std::uint8_t> grain =
                read_bytes(&io, kGrainBytes, static_cast<std::size_t>(kGrainBytes));

            check(grain.size() == static_cast<std::size_t>(kGrainBytes) &&
                      std::equal(g1.begin(), g1.begin() + 512, grain.begin()) &&
                      all_equal(slice_bytes(grain, 512U, 1000U), 0U) &&
                      std::equal(g1.begin() + 1512, g1.end(), grain.begin() + 1512),
                "vmdk discard partial grain zeroes only requested range");
        }

        check(vmdk_file_discard_range(&io, 3U * kGrainBytes + 10U, 100U) == IMG_STATUS_OK &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk discard partial unallocated grain");
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.allocated_grains == 2U &&
                  read_u32_file(file.text(), kPrimaryGtOffset + 12U) == 0U &&
                  all_equal(read_bytes(&io, 3U * kGrainBytes, 4096U), 0U),
            "vmdk discard partial unallocated grain does not allocate");

        check(write_bytes(&io, kGrainBytes, g1.data(), g1.size()),
            "vmdk discard rewrites grain 1 for cross-grain test");
        check(vmdk_file_discard_range(
                  &io,
                  kGrainBytes + 1000U,
                  kGrainBytes + 500U) == IMG_STATUS_OK &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk discard spans grain boundary");
        {
            const std::vector<std::uint8_t> grain1 =
                read_bytes(&io, kGrainBytes, static_cast<std::size_t>(kGrainBytes));
            const std::vector<std::uint8_t> grain2_head =
                read_bytes(&io, 2U * kGrainBytes, 512U);

            check(grain1.size() == static_cast<std::size_t>(kGrainBytes) &&
                      std::equal(g1.begin(), g1.begin() + 1000, grain1.begin()) &&
                      all_equal(slice_bytes(grain1, 1000U, kGrainBytes - 1000U), 0U) &&
                      all_equal(grain2_head, 0U),
                "vmdk discard spans grain boundary correctly");
            check(read_u32_file(file.text(), kPrimaryGtOffset + 8U) == 0U,
                "vmdk discard cross-grain leaves unallocated grain unallocated");
        }

        check(vmdk_file_discard_range(&io, kSmallSize, 1U) == IMG_STATUS_INVALID_ARGUMENT,
            "vmdk discard rejects offset at end");
        check(vmdk_file_discard_range(&io, kSmallSize - 512U, 1024U) == IMG_STATUS_INVALID_ARGUMENT,
            "vmdk discard rejects range crossing end");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk discard flushes base image");
        img_instance_close(&io);

        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
            "vmdk reopens discarded base image");
        check(all_equal(read_bytes(&io, 0U, 4096U), 0U) &&
                  all_equal(read_bytes(&io, 2U * kGrainBytes, 4096U), 0U) &&
                  read_bytes(&io, 5U * kGrainBytes + 100U, partial.size()) == partial,
            "vmdk discarded base content persists after reopen");

        check(byteio_fill_range(&io.io, 4U * kGrainBytes, kGrainBytes, 0U) == BYTEIO_STATUS_OK &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk fill_range zero on unallocated base grain");
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.allocated_grains == 3U &&
                  read_u32_file(file.text(), kPrimaryGtOffset + 16U) == 512U,
            "vmdk fill_range(0) allocates zero grain unlike discard");
        check(vmdk_file_discard_range(&io, 4U * kGrainBytes, kGrainBytes) == IMG_STATUS_OK &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK &&
                  vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.allocated_grains == 2U &&
                  read_u32_file(file.text(), kPrimaryGtOffset + 16U) == 0U,
            "vmdk discard releases fill_range allocated zero grain");
        img_instance_close(&io);

        check(open_vmdk(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY, 0U, &io) ==
                  IMG_STATUS_OK,
            "vmdk opens discarded image read-only");
        check(vmdk_file_discard_range(&io, 0U, 512U) == IMG_STATUS_UNSUPPORTED,
            "vmdk discard rejects read-only image");
        img_instance_close(&io);
    }

    {
        TempFile file("vmdk-discard-zeroed", ".vmdk");
        img_instance io{};
        vmdk_file_info info{};

        check(open_vmdk_options_zeroed(
                  file.text(),
                  IMG_OPEN_FLAG_MUST_CREATE,
                  VMDK_SUBFORMAT_MONOLITHIC_SPARSE,
                  kSmallSize,
                  1U,
                  &io) == IMG_STATUS_OK,
            "vmdk discard creates zeroed-grain base image");
        check(write_bytes(&io, 0U, g0.data(), g0.size()) &&
                  byteio_fill_range(&io.io, kGrainBytes, kGrainBytes, 0U) == BYTEIO_STATUS_OK &&
                  write_bytes(&io, 3U * kGrainBytes, g1.data(), g1.size()) &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk discard seeds zeroed-grain base");
        check(read_u32_file(file.text(), kPrimaryGtOffset) == 128U &&
                  read_u32_file(file.text(), kPrimaryGtOffset + 4U) == 1U,
            "vmdk zeroed base has allocated grain 0 and GTE=1 grain 1");
        check(vmdk_file_discard_range(&io, kGrainBytes + 100U, 50U) == IMG_STATUS_OK &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK &&
                  read_u32_file(file.text(), kPrimaryGtOffset + 4U) == 1U,
            "vmdk discard partial GTE=1 keeps explicit zero");
        check(vmdk_file_discard_range(&io, 2U * kGrainBytes, kGrainBytes) == IMG_STATUS_OK &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK &&
                  read_u32_file(file.text(), kPrimaryGtOffset + 8U) == 0U,
            "vmdk discard unallocated zeroed base grain keeps GTE=0");
        check(vmdk_file_discard_range(&io, 0U, kGrainBytes) == IMG_STATUS_OK &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK &&
                  read_u32_file(file.text(), kPrimaryGtOffset) == 0U,
            "vmdk discard full allocated zeroed base grain releases to GTE=0");
        check(vmdk_file_discard_range(&io, kGrainBytes, kGrainBytes) == IMG_STATUS_OK &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK &&
                  read_u32_file(file.text(), kPrimaryGtOffset + 4U) == 0U,
            "vmdk discard full GTE=1 base grain releases to GTE=0");
        check(vmdk_file_discard_range(&io, 3U * kGrainBytes + 512U, 1000U) == IMG_STATUS_OK &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK &&
                  read_u32_file(file.text(), kPrimaryGtOffset + 12U) == 256U,
            "vmdk discard partial allocated zeroed base grain keeps allocation");
        {
            const std::vector<std::uint8_t> grain =
                read_bytes(&io, 3U * kGrainBytes, static_cast<std::size_t>(kGrainBytes));

            check(grain.size() == static_cast<std::size_t>(kGrainBytes) &&
                      std::equal(g1.begin(), g1.begin() + 512, grain.begin()) &&
                      all_equal(slice_bytes(grain, 512U, 1000U), 0U) &&
                      std::equal(g1.begin() + 1512, g1.end(), grain.begin() + 1512),
                "vmdk discard zeroed base partial grain content");
        }
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.allocated_grains == 1U,
            "vmdk discard zeroed base allocation count");
        img_instance_close(&io);
    }

    {
        TempDir dir("vmdk-discard-flat");
        img_instance io{};
        const std::string flat = (dir.path() / "disk.vmdk").string();
        const std::string split_flat = (dir.path() / "splitflat.vmdk").string();

        check(open_vmdk_options(
                  flat,
                  IMG_OPEN_FLAG_MUST_CREATE,
                  VMDK_SUBFORMAT_MONOLITHIC_FLAT,
                  512U * 1024U,
                  0U,
                  &io) == IMG_STATUS_OK,
            "vmdk opens monolithicFlat for discard rejection");
        check(vmdk_file_discard_range(&io, 0U, 512U) == IMG_STATUS_UNSUPPORTED,
            "vmdk discard rejects monolithicFlat");
        check(vmdk_file_discard_range(&io, 0U, 0U) == IMG_STATUS_UNSUPPORTED,
            "vmdk discard rejects flat even for zero length");
        img_instance_close(&io);

        check(open_vmdk_options(
                  split_flat,
                  IMG_OPEN_FLAG_MUST_CREATE,
                  VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_FLAT,
                  kSmallSize,
                  512U * 1024U,
                  &io) == IMG_STATUS_OK,
            "vmdk opens split flat for discard rejection");
        check(vmdk_file_discard_range(&io, 0U, 512U) == IMG_STATUS_UNSUPPORTED,
            "vmdk discard rejects twoGbMaxExtentFlat");
        img_instance_close(&io);
    }

    {
        TempDir dir("vmdk-discard-split");
        const std::string path = (dir.path() / "split.vmdk").string();
        img_instance io{};
        vmdk_file_info info{};
        const std::vector<std::uint8_t> last_extent0 = make_pattern(0x44U, static_cast<std::size_t>(kGrainBytes));
        const std::vector<std::uint8_t> first_extent1 = make_pattern(0x55U, static_cast<std::size_t>(kGrainBytes));

        check(open_vmdk_options(
                  path,
                  IMG_OPEN_FLAG_MUST_CREATE,
                  VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_SPARSE,
                  kSmallSize,
                  512U * 1024U,
                  &io) == IMG_STATUS_OK,
            "vmdk creates split sparse for discard");
        check(write_bytes(&io, 7U * kGrainBytes, last_extent0.data(), last_extent0.size()) &&
                  write_bytes(&io, 8U * kGrainBytes, first_extent1.data(), first_extent1.size()),
            "vmdk split sparse writes grains across extent boundary");
        check(vmdk_file_discard_range(
                  &io,
                  7U * kGrainBytes + 512U,
                  kGrainBytes) == IMG_STATUS_OK,
            "vmdk discard spans split extent boundary");
        {
            const std::vector<std::uint8_t> head0 = read_bytes(&io, 7U * kGrainBytes, 512U);
            const std::vector<std::uint8_t> tail0 =
                read_bytes(&io, 7U * kGrainBytes + 512U, kGrainBytes - 512U);
            const std::vector<std::uint8_t> head1 = read_bytes(&io, 8U * kGrainBytes, 512U);
            const std::vector<std::uint8_t> tail1 =
                read_bytes(&io, 8U * kGrainBytes + 512U, kGrainBytes - 512U);

            check(head0 == slice_bytes(last_extent0, 0U, 512U) &&
                      all_equal(tail0, 0U) &&
                      all_equal(head1, 0U) &&
                      tail1 == slice_bytes(first_extent1, 512U, kGrainBytes - 512U),
                "vmdk discard split extent boundary content");
        }
        check(vmdk_file_discard_range(&io, 8U * kGrainBytes, kGrainBytes) == IMG_STATUS_OK &&
                  all_equal(read_bytes(&io, 8U * kGrainBytes, 4096U), 0U) &&
                  vmdk_file_get_info(&io, &info) == IMG_STATUS_OK,
            "vmdk discard full grain in second split extent");
        check(vmdk_file_discard_range(&io, kGrainBytes, kGrainBytes) == IMG_STATUS_OK,
            "vmdk discard unallocated grain in first split extent");
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.allocated_grains == 1U,
            "vmdk split sparse discard allocation count");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk split sparse discard flush");
        img_instance_close(&io);

        check(open_vmdk(path, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
            "vmdk reopens split sparse after discard");
        check(read_bytes(&io, 7U * kGrainBytes, 512U) == slice_bytes(last_extent0, 0U, 512U) &&
                  all_equal(read_bytes(&io, 8U * kGrainBytes, 4096U), 0U),
            "vmdk split sparse discard persists");
        img_instance_close(&io);
    }
}

void test_discard_child()
{
    constexpr std::uint32_t kPrimaryGtOffset = 27U * kSector;

    {
        TempDir dir("vmdk-discard-child");
        const std::string base = (dir.path() / "base.vmdk").string();
        const std::string child = (dir.path() / "child.vmdk").string();
        img_instance io{};
        vmdk_file_info info{};
        const std::vector<std::uint8_t> base_pattern =
            make_pattern(0x41U, static_cast<std::size_t>(kSmallSize));
        const std::vector<std::uint8_t> patch = make_pattern(0x77U, 37U);

        check(open_vmdk(base, IMG_OPEN_FLAG_MUST_CREATE, kSmallSize, &io) == IMG_STATUS_OK &&
                  write_bytes(&io, 0U, base_pattern.data(), base_pattern.size()) &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk discard child writes parent");
        img_instance_close(&io);
        const std::vector<std::uint8_t> base_before = snapshot_file_bytes(base);

        check(create_child_image(
                  child,
                  base,
                  kSmallSize,
                  VMDK_PARENT_LINK_QEMU_VMWARE,
                  &io) == IMG_STATUS_OK,
            "vmdk discard creates child image");
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK,
            "vmdk discard child initial info");
        const std::uint32_t initial_cid = info.cid;

        check(vmdk_file_discard_range(&io, 0U, kGrainBytes) == IMG_STATUS_OK,
            "vmdk child discards unallocated full grain");
        check(read_u32_file(child, kPrimaryGtOffset) == 128U &&
                  vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.allocated_grains == 1U &&
                  all_equal(read_bytes(&io, 0U, static_cast<std::size_t>(kGrainBytes)), 0U),
            "vmdk child full discard allocates zero grain and reads zero");
        check(read_bytes(&io, 5U * kGrainBytes, 4096U) ==
                  slice_bytes(base_pattern, 5U * kGrainBytes, 4096U),
            "vmdk child discard leaves other grains on parent");

        check(vmdk_file_discard_range(&io, kGrainBytes + 512U, 1000U) == IMG_STATUS_OK,
            "vmdk child partial discard of unallocated grain");
        check(read_u32_file(child, kPrimaryGtOffset + 4U) == 256U,
            "vmdk child partial discard allocates COW grain");
        {
            const std::vector<std::uint8_t> grain =
                read_bytes(&io, kGrainBytes, static_cast<std::size_t>(kGrainBytes));
            const std::vector<std::uint8_t> parent_grain =
                slice_bytes(base_pattern, kGrainBytes, kGrainBytes);

            check(grain.size() == static_cast<std::size_t>(kGrainBytes) &&
                      std::equal(parent_grain.begin(), parent_grain.begin() + 512, grain.begin()) &&
                      all_equal(slice_bytes(grain, 512U, 1000U), 0U) &&
                      std::equal(
                          parent_grain.begin() + 1512,
                          parent_grain.end(),
                          grain.begin() + 1512),
                "vmdk child partial discard keeps parent bytes outside range");
        }

        check(vmdk_file_discard_range(&io, kGrainBytes, kGrainBytes) == IMG_STATUS_OK &&
                  read_u32_file(child, kPrimaryGtOffset + 4U) == 256U &&
                  all_equal(read_bytes(&io, kGrainBytes, static_cast<std::size_t>(kGrainBytes)), 0U),
            "vmdk child full discard of allocated non-zeroed grain zeroes in place");

        check(write_bytes(&io, 2U * kGrainBytes, patch.data(), patch.size()),
            "vmdk child writes partial grain");
        check(vmdk_file_discard_range(&io, 2U * kGrainBytes + 10U, 5U) == IMG_STATUS_OK,
            "vmdk child partial discard of allocated grain");
        {
            std::vector<std::uint8_t> expected =
                slice_bytes(base_pattern, 2U * kGrainBytes, static_cast<std::size_t>(kGrainBytes));

            std::copy(patch.begin(), patch.end(), expected.begin());
            std::fill(expected.begin() + 10, expected.begin() + 15, std::uint8_t{ 0 });
            check(read_bytes(&io, 2U * kGrainBytes, static_cast<std::size_t>(kGrainBytes)) == expected,
                "vmdk child partial discard zeroes sub-range of allocated grain");
        }

        check(byteio_fill_range(&io.io, 3U * kGrainBytes, kGrainBytes, 0U) == BYTEIO_STATUS_OK &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK &&
                  read_u32_file(child, kPrimaryGtOffset + 12U) == 512U &&
                  all_equal(read_bytes(&io, 3U * kGrainBytes, 4096U), 0U),
            "vmdk child fill_range(0) keeps normal write-zero semantics");
        check(vmdk_file_discard_range(&io, kSmallSize, 1U) == IMG_STATUS_INVALID_ARGUMENT,
            "vmdk child discard rejects out-of-range");
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.cid != initial_cid &&
                  info.allocated_grains == 4U,
            "vmdk child discard updates CID and allocation count");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk child discard flush");
        img_instance_close(&io);

        check(snapshot_file_bytes(base) == base_before,
            "vmdk child discard leaves parent bytes unchanged");
        check(open_vmdk(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
            "vmdk reopens child after discard");
        check(all_equal(read_bytes(&io, 0U, 4096U), 0U) &&
                  all_equal(read_bytes(&io, kGrainBytes, 4096U), 0U) &&
                  all_equal(read_bytes(&io, 3U * kGrainBytes, 4096U), 0U) &&
                  read_bytes(&io, 8U * kGrainBytes, 4096U) ==
                      slice_bytes(base_pattern, 8U * kGrainBytes, 4096U),
            "vmdk child discard persists and still reads parent for untouched grains");
        img_instance_close(&io);
    }

    {
        TempDir dir("vmdk-discard-child-zeroed");
        const std::string base = (dir.path() / "base.vmdk").string();
        const std::string child = (dir.path() / "child.vmdk").string();
        img_instance io{};
        vmdk_open_options options{};
        vmdk_file_info info{};
        const std::vector<std::uint8_t> base_pattern =
            make_pattern(0x5aU, static_cast<std::size_t>(kSmallSize));

        check(open_vmdk(base, IMG_OPEN_FLAG_MUST_CREATE, kSmallSize, &io) == IMG_STATUS_OK &&
                  write_bytes(&io, 0U, base_pattern.data(), base_pattern.size()) &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk zeroed discard child writes parent");
        img_instance_close(&io);
        const std::vector<std::uint8_t> base_before = snapshot_file_bytes(base);

        options.subformat = VMDK_SUBFORMAT_MONOLITHIC_SPARSE;
        options.create_size_bytes = 0U;
        options.create_parent_path = base.c_str();
        options.create_parent_link_type = VMDK_PARENT_LINK_QEMU_VMWARE;
        options.zeroed_grain = 1U;
        check(vmdk_open_with_options(
                  child.c_str(),
                  IMG_OPEN_FLAG_MUST_CREATE,
                  &options,
                  &io) == IMG_STATUS_OK,
            "vmdk creates zeroed-grain child for discard");

        check(vmdk_file_discard_range(&io, 0U, kGrainBytes) == IMG_STATUS_OK &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk zeroed child full discard over parent grain");
        check(read_u32_file(child, kPrimaryGtOffset) == 1U &&
                  read_u32_file(child, 22U * kSector) == 1U &&
                  file_size_of(child) == 128U * kSector &&
                  vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.allocated_grains == 0U &&
                  all_equal(read_bytes(&io, 0U, 4096U), 0U),
            "vmdk zeroed child full discard stores GTE=1 and reads zero");

        check(vmdk_file_discard_range(&io, kGrainBytes + 512U, 1000U) == IMG_STATUS_OK &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk zeroed child partial discard of unallocated grain");
        check(read_u32_file(child, kPrimaryGtOffset + 4U) == 128U &&
                  vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.allocated_grains == 1U,
            "vmdk zeroed child partial discard COWs parent grain");
        {
            const std::vector<std::uint8_t> grain =
                read_bytes(&io, kGrainBytes, static_cast<std::size_t>(kGrainBytes));
            const std::vector<std::uint8_t> parent_grain =
                slice_bytes(base_pattern, kGrainBytes, kGrainBytes);

            check(grain.size() == static_cast<std::size_t>(kGrainBytes) &&
                      std::equal(parent_grain.begin(), parent_grain.begin() + 512, grain.begin()) &&
                      all_equal(slice_bytes(grain, 512U, 1000U), 0U) &&
                      std::equal(
                          parent_grain.begin() + 1512,
                          parent_grain.end(),
                          grain.begin() + 1512),
                "vmdk zeroed child partial discard content");
        }
        check(vmdk_file_discard_range(&io, kGrainBytes, kGrainBytes) == IMG_STATUS_OK &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK &&
                  read_u32_file(child, kPrimaryGtOffset + 4U) == 1U &&
                  vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.allocated_grains == 0U &&
                  all_equal(read_bytes(&io, kGrainBytes, 4096U), 0U),
            "vmdk zeroed child full discard releases to GTE=1");
        check(vmdk_file_discard_range(&io, kGrainBytes + 10U, 50U) == IMG_STATUS_OK &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK &&
                  read_u32_file(child, kPrimaryGtOffset + 4U) == 1U,
            "vmdk zeroed child partial discard of GTE=1 keeps GTE=1");
        check(vmdk_file_discard_range(&io, 2U * kGrainBytes + 100U, 37U) == IMG_STATUS_OK &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk zeroed child partial discard of another unallocated grain");
        {
            const std::uint32_t gte2 = read_u32_file(child, kPrimaryGtOffset + 8U);

            check(gte2 > 1U &&
                      vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                      info.allocated_grains == 1U,
                "vmdk zeroed child partial discard allocates non-zeroed COW grain");
            check(vmdk_file_discard_range(&io, 2U * kGrainBytes, kGrainBytes) == IMG_STATUS_OK &&
                      byteio_flush(&io.io) == BYTEIO_STATUS_OK &&
                      read_u32_file(child, kPrimaryGtOffset + 8U) == 1U &&
                      vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                      info.allocated_grains == 0U &&
                      all_equal(read_bytes(&io, 2U * kGrainBytes, 4096U), 0U),
                "vmdk zeroed child full discard of allocated grain becomes GTE=1");
        }
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk zeroed child discard flush");
        img_instance_close(&io);
        check(snapshot_file_bytes(base) == base_before,
            "vmdk zeroed child discard leaves parent unchanged");

        check(open_vmdk(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
            "vmdk reopens zeroed child after discard");
        check(all_equal(read_bytes(&io, 0U, 4096U), 0U) &&
                  all_equal(read_bytes(&io, kGrainBytes, 4096U), 0U) &&
                  read_bytes(&io, 4U * kGrainBytes, 4096U) ==
                      slice_bytes(base_pattern, 4U * kGrainBytes, 4096U),
            "vmdk zeroed child discard persists and does not fall back to parent");
        img_instance_close(&io);
    }
}

void test_compact()
{
    {
        TempDir dir("vmdk-compact-base");
        const std::string path = (dir.path() / "disk.vmdk").string();
        img_instance io{};
        vmdk_file_info info{};
        vmdk_compact_result result{};
        vmdk_repair_result repair{};
        const std::vector<std::uint8_t> grain0 = make_pattern(0x11U, static_cast<std::size_t>(kGrainBytes));
        const std::vector<std::uint8_t> grain4 = make_pattern(0x22U, static_cast<std::size_t>(kGrainBytes));
        const std::vector<std::uint8_t> partial = make_pattern(0x33U, 500U);
        const std::vector<std::uint8_t> zeros(static_cast<std::size_t>(kGrainBytes), 0U);
        std::vector<std::uint8_t> expected(static_cast<std::size_t>(kSmallSize), 0U);

        check(open_vmdk(path, IMG_OPEN_FLAG_MUST_CREATE, kSmallSize, &io) == IMG_STATUS_OK,
            "vmdk compact creates base image");
        check(write_bytes(&io, 0U, grain0.data(), grain0.size()) &&
                  write_bytes(&io, 2U * kGrainBytes, zeros.data(), zeros.size()) &&
                  write_bytes(&io, 4U * kGrainBytes, grain4.data(), grain4.size()) &&
                  write_bytes(&io, 6U * kGrainBytes + 100U, partial.data(), partial.size()) &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk compact seeds base grains");
        std::copy(grain0.begin(), grain0.end(), expected.begin());
        std::copy(grain4.begin(), grain4.end(), expected.begin() + static_cast<std::ptrdiff_t>(4U * kGrainBytes));
        std::copy(
            partial.begin(),
            partial.end(),
            expected.begin() + static_cast<std::ptrdiff_t>(6U * kGrainBytes + 100U));
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.allocated_grains == 4U,
            "vmdk compact base has four allocated grains");
        const std::uint32_t cid_before = info.cid;
        const std::uint64_t size_before = info.host_size_bytes;

        check(vmdk_file_compact(&io, &result) == IMG_STATUS_OK,
            "vmdk compacts base image");
        check(result.old_size_bytes == size_before &&
                  result.new_size_bytes < result.old_size_bytes &&
                  result.old_allocated_grains == 4U &&
                  result.new_allocated_grains == 3U &&
                  result.released_grains == 1U,
            "vmdk compact base result reports reclaimed zero grain");
        check(file_size_of(path) == result.new_size_bytes,
            "vmdk compact base shrinks host file");
        check(!has_temp_file(dir.path()) && regular_file_count(dir.path()) == 1U,
            "vmdk compact base leaves no temp files");
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.allocated_grains == 3U &&
                  info.cid == cid_before &&
                  info.size_bytes == kSmallSize &&
                  info.host_size_bytes == result.new_size_bytes,
            "vmdk compact base info after compact");
        check(read_bytes(&io, 0U, static_cast<std::size_t>(kSmallSize)) == expected,
            "vmdk compact base preserves logical content");
        check(read_u32_file(path, 27U * kSector + 8U) == 0U &&
                  read_u32_file(path, 27U * kSector) == 128U,
            "vmdk compact base releases zero grain GTE");
        check(vmdk_file_check_and_repair(&io, 0U, &repair) == IMG_STATUS_OK,
            "vmdk compact base passes metadata check");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk compact base flush");
        img_instance_close(&io);

        check(open_vmdk(path, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
            "vmdk reopens compacted base image");
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.allocated_grains == 3U &&
                  info.cid == cid_before &&
                  info.size_bytes == kSmallSize,
            "vmdk compacted base reopened info");
        check(read_bytes(&io, 0U, static_cast<std::size_t>(kSmallSize)) == expected,
            "vmdk compacted base content survives reopen");
        check(vmdk_file_compact(&io, &result) == IMG_STATUS_OK &&
                  result.released_grains == 0U &&
                  result.old_size_bytes == result.new_size_bytes,
            "vmdk compacting an already compacted image is stable");
        img_instance_close(&io);

        {
            TempDir flags_dir("vmdk-compact-no-rgd");
            const std::string flags_path = (flags_dir.path() / "disk.vmdk").string();
            vmdk_compact_result flags_result{};
            const std::vector<std::uint8_t> data =
                make_pattern(0x2aU, static_cast<std::size_t>(kGrainBytes));

            check(open_vmdk(flags_path, IMG_OPEN_FLAG_MUST_CREATE, kSmallSize, &io) == IMG_STATUS_OK &&
                      write_bytes(&io, 0U, data.data(), data.size()) &&
                      byteio_flush(&io.io) == BYTEIO_STATUS_OK &&
                      patch_header_u32(flags_path, VMDK_HEADER_OFFSET_FLAGS, 1U),
                "vmdk compact flags=1 setup");
            img_instance_close(&io);
            check(open_vmdk(flags_path, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK &&
                      vmdk_file_compact(&io, &flags_result) == IMG_STATUS_OK &&
                      read_u32_file(flags_path, VMDK_HEADER_OFFSET_FLAGS) == 1U &&
                      read_bytes(&io, 0U, static_cast<std::size_t>(kGrainBytes)) == data,
                "vmdk compact preserves flags without redundant GD/GT");
            img_instance_close(&io);
            check(open_vmdk(flags_path, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK &&
                      read_bytes(&io, 0U, static_cast<std::size_t>(kGrainBytes)) == data,
                "vmdk reopens compacted flags=1 image");
            img_instance_close(&io);
        }

        {
            TempDir empty_dir("vmdk-compact-empty");
            const std::string empty = (empty_dir.path() / "empty.vmdk").string();

            check(open_vmdk(empty, IMG_OPEN_FLAG_MUST_CREATE, kSmallSize, &io) == IMG_STATUS_OK &&
                      vmdk_file_compact(&io, &result) == IMG_STATUS_OK &&
                      result.old_allocated_grains == 0U &&
                      result.new_allocated_grains == 0U &&
                      result.new_size_bytes == 128U * kSector &&
                      file_size_of(empty) == 128U * kSector,
                "vmdk compact empty image keeps metadata-only size");
            img_instance_close(&io);
        }
    }

    {
        TempDir dir("vmdk-compact-child");
        const std::string base = (dir.path() / "base.vmdk").string();
        const std::string child = (dir.path() / "child.vmdk").string();
        img_instance io{};
        vmdk_file_info info{};
        vmdk_compact_result result{};
        vmdk_descriptor descriptor{};
        const std::vector<std::uint8_t> base_pattern =
            make_pattern(0x61U, static_cast<std::size_t>(kSmallSize));
        const std::vector<std::uint8_t> diff =
            make_pattern(0x99U, static_cast<std::size_t>(kGrainBytes));
        const std::vector<std::uint8_t> zeros(static_cast<std::size_t>(kGrainBytes), 0U);
        std::vector<std::uint8_t> expected = base_pattern;

        check(open_vmdk(base, IMG_OPEN_FLAG_MUST_CREATE, kSmallSize, &io) == IMG_STATUS_OK &&
                  write_bytes(&io, 0U, base_pattern.data(), base_pattern.size()) &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk compact child writes parent");
        img_instance_close(&io);
        const std::vector<std::uint8_t> base_before = snapshot_file_bytes(base);

        check(create_child_image(
                  child,
                  base,
                  kSmallSize,
                  VMDK_PARENT_LINK_QEMU_VMWARE,
                  &io) == IMG_STATUS_OK,
            "vmdk compact creates child image");
        check(write_bytes(&io, 0U, base_pattern.data(), static_cast<std::size_t>(kGrainBytes)) &&
                  write_bytes(&io, kGrainBytes, diff.data(), diff.size()) &&
                  write_bytes(&io, 2U * kGrainBytes, zeros.data(), zeros.size()) &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk compact child seeds grains");
        std::copy(diff.begin(), diff.end(), expected.begin() + static_cast<std::ptrdiff_t>(kGrainBytes));
        std::fill(
            expected.begin() + static_cast<std::ptrdiff_t>(2U * kGrainBytes),
            expected.begin() + static_cast<std::ptrdiff_t>(3U * kGrainBytes),
            std::uint8_t{ 0 });
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.allocated_grains == 3U,
            "vmdk compact child allocation before compact");
        const std::uint32_t child_cid = info.cid;
        const std::uint64_t child_size_before = info.host_size_bytes;

        check(vmdk_file_compact(&io, &result) == IMG_STATUS_OK,
            "vmdk compacts child image");
        check(result.old_size_bytes == child_size_before &&
                  result.new_size_bytes < result.old_size_bytes &&
                  result.old_allocated_grains == 3U &&
                  result.new_allocated_grains == 2U &&
                  result.released_grains == 1U,
            "vmdk compact child releases parent-identical grain");
        check(read_u32_file(child, 27U * kSector) == 0U,
            "vmdk compact child releases parent-equal grain to GTE=0");
        check(read_u32_file(child, 27U * kSector + 4U) != 0U &&
                  read_u32_file(child, 27U * kSector + 8U) != 0U,
            "vmdk compact child keeps differing and zero grains");
        check(read_bytes(&io, 0U, static_cast<std::size_t>(kSmallSize)) == expected,
            "vmdk compact child preserves logical content");
        {
            vmdk_descriptor base_descriptor{};

            check(parse_disk_descriptor(base, true, &base_descriptor) &&
                      parse_disk_descriptor(child, true, &descriptor) &&
                      descriptor.cid == child_cid &&
                      descriptor.parent_cid == base_descriptor.cid &&
                      descriptor.has_parent_file_hint != 0,
                "vmdk compact child descriptor preserves CID and parent chain");
        }
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.cid == child_cid &&
                  info.allocated_grains == 2U &&
                  info.host_size_bytes == result.new_size_bytes,
            "vmdk compact child info after compact");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk compact child flush");
        img_instance_close(&io);
        check(snapshot_file_bytes(base) == base_before,
            "vmdk compact child leaves parent unchanged");
        check(!has_temp_file(dir.path()) && regular_file_count(dir.path()) == 2U,
            "vmdk compact child leaves no temp files");

        check(open_vmdk(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
            "vmdk reopens compacted child image");
        check(read_bytes(&io, 0U, static_cast<std::size_t>(kSmallSize)) == expected,
            "vmdk compacted child content survives reopen with parent chain");
        check(read_u32_file(child, 27U * kSector) == 0U &&
                  read_u32_file(child, 27U * kSector + 4U) != 0U,
            "vmdk compacted child keeps release/parent behavior after reopen");
        img_instance_close(&io);
    }

    {
        TempDir dir("vmdk-compact-child-zeroed");
        const std::string base = (dir.path() / "base.vmdk").string();
        const std::string child = (dir.path() / "child.vmdk").string();
        img_instance io{};
        vmdk_open_options options{};
        vmdk_file_info info{};
        vmdk_compact_result result{};
        const std::vector<std::uint8_t> base_pattern =
            make_pattern(0x72U, static_cast<std::size_t>(kSmallSize));
        const std::vector<std::uint8_t> zeros(static_cast<std::size_t>(kGrainBytes), 0U);
        const std::vector<std::uint8_t> patch = make_pattern(0x83U, 50U);
        std::vector<std::uint8_t> expected = base_pattern;

        check(open_vmdk(base, IMG_OPEN_FLAG_MUST_CREATE, kSmallSize, &io) == IMG_STATUS_OK &&
                  write_bytes(&io, 0U, base_pattern.data(), base_pattern.size()) &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk compact zeroed child writes parent");
        img_instance_close(&io);
        const std::vector<std::uint8_t> base_before = snapshot_file_bytes(base);

        options.subformat = VMDK_SUBFORMAT_MONOLITHIC_SPARSE;
        options.create_size_bytes = 0U;
        options.create_parent_path = base.c_str();
        options.create_parent_link_type = VMDK_PARENT_LINK_QEMU_VMWARE;
        options.zeroed_grain = 1U;
        check(vmdk_open_with_options(
                  child.c_str(),
                  IMG_OPEN_FLAG_MUST_CREATE,
                  &options,
                  &io) == IMG_STATUS_OK,
            "vmdk creates zeroed-grain child for compact");
        check(write_bytes(&io, 0U, patch.data(), patch.size()) &&
                  write_bytes(&io, 0U, zeros.data(), zeros.size()) &&
                  byteio_fill_range(&io.io, kGrainBytes, kGrainBytes, 0U) == BYTEIO_STATUS_OK &&
                  write_bytes(&io, 2U * kGrainBytes + 100U, patch.data(), patch.size()),
            "vmdk compact zeroed child seeds grains");
        std::fill(
            expected.begin(),
            expected.begin() + static_cast<std::ptrdiff_t>(kGrainBytes),
            std::uint8_t{ 0 });
        std::fill(
            expected.begin() + static_cast<std::ptrdiff_t>(kGrainBytes),
            expected.begin() + static_cast<std::ptrdiff_t>(2U * kGrainBytes),
            std::uint8_t{ 0 });
        std::copy(
            patch.begin(),
            patch.end(),
            expected.begin() + static_cast<std::ptrdiff_t>(2U * kGrainBytes + 100U));
        check(read_u32_file(child, 27U * kSector) == 128U &&
                  read_u32_file(child, 27U * kSector + 4U) == 1U &&
                  vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.allocated_grains == 2U,
            "vmdk compact zeroed child starts with allocated zero grain and GTE=1");
        const std::uint64_t child_size_before = info.host_size_bytes;

        check(vmdk_file_compact(&io, &result) == IMG_STATUS_OK,
            "vmdk compacts zeroed-grain child");
        check(result.old_size_bytes == child_size_before &&
                  result.new_size_bytes < result.old_size_bytes &&
                  result.old_allocated_grains == 2U &&
                  result.new_allocated_grains == 1U &&
                  result.released_grains == 1U,
            "vmdk compact zeroed child converts allocated zero grain to GTE=1");
        check(read_u32_file(child, 27U * kSector) == 1U &&
                  read_u32_file(child, 27U * kSector + 4U) == 1U &&
                  read_u32_file(child, 27U * kSector + 8U) > 1U,
            "vmdk compact zeroed child GTE results");
        check(read_bytes(&io, 0U, static_cast<std::size_t>(kSmallSize)) == expected,
            "vmdk compact zeroed child preserves logical content");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk compact zeroed child flush");
        img_instance_close(&io);
        check(snapshot_file_bytes(base) == base_before,
            "vmdk compact zeroed child leaves parent unchanged");

        check(open_vmdk(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
            "vmdk reopens compacted zeroed child");
        check(read_bytes(&io, 0U, static_cast<std::size_t>(kSmallSize)) == expected,
            "vmdk compacted zeroed child content survives reopen");
        img_instance_close(&io);
    }

    {
        TempDir dir("vmdk-compact-reject");
        img_instance io{};
        const std::string flat = (dir.path() / "disk.vmdk").string();
        const std::string split = (dir.path() / "split.vmdk").string();

        check(open_vmdk_options(
                  flat,
                  IMG_OPEN_FLAG_MUST_CREATE,
                  VMDK_SUBFORMAT_MONOLITHIC_FLAT,
                  512U * 1024U,
                  0U,
                  &io) == IMG_STATUS_OK,
            "vmdk opens monolithicFlat for compact rejection");
        check(vmdk_file_compact(&io, nullptr) == IMG_STATUS_UNSUPPORTED,
            "vmdk compact rejects monolithicFlat");
        img_instance_close(&io);
        std::filesystem::remove(flat);
        std::filesystem::remove((dir.path() / "disk-flat.vmdk").string());

        check(open_vmdk_options(
                  split,
                  IMG_OPEN_FLAG_MUST_CREATE,
                  VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_SPARSE,
                  kSmallSize,
                  512U * 1024U,
                  &io) == IMG_STATUS_OK,
            "vmdk opens split sparse for compact rejection");
        check(vmdk_file_compact(&io, nullptr) == IMG_STATUS_UNSUPPORTED,
            "vmdk compact rejects twoGbMaxExtentSparse");
        img_instance_close(&io);

        {
            TempDir ro_dir("vmdk-compact-readonly");
            const std::string ro = (ro_dir.path() / "disk.vmdk").string();

            check(create_valid_image(ro) &&
                      open_vmdk(ro, IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY, 0U, &io) ==
                          IMG_STATUS_OK,
                "vmdk opens read-only for compact rejection");
            const std::vector<std::uint8_t> before = snapshot_file_bytes(ro);

            check(vmdk_file_compact(&io, nullptr) == IMG_STATUS_UNSUPPORTED,
                "vmdk compact rejects read-only image");
            img_instance_close(&io);
            check(snapshot_file_bytes(ro) == before,
                "vmdk compact read-only leaves file unchanged");
        }

        {
            TempDir fail_dir("vmdk-compact-failure");
            const std::string path = (fail_dir.path() / "disk.vmdk").string();
            const std::vector<std::uint8_t> grain = make_pattern(0x44U, static_cast<std::size_t>(kGrainBytes));
            std::vector<std::uint8_t> patched;
            const std::vector<std::uint8_t> invalid_gte = { 0xf0U, 0xffU, 0xffU, 0xffU };

            check(open_vmdk(path, IMG_OPEN_FLAG_MUST_CREATE, kSmallSize, &io) == IMG_STATUS_OK &&
                      write_bytes(&io, 0U, grain.data(), grain.size()) &&
                      byteio_flush(&io.io) == BYTEIO_STATUS_OK,
                "vmdk compact failure setup");
            check(patch_bytes(path, 27U * kSector + 4U, invalid_gte.data(), invalid_gte.size()),
                "vmdk compact failure patches old GT");
            patched = snapshot_file_bytes(path);
            check(vmdk_file_compact(&io, nullptr) == IMG_STATUS_LAYOUT_ERROR,
                "vmdk compact failure rejects corrupt old GTE");
            check(!has_temp_file(fail_dir.path()) &&
                      regular_file_count(fail_dir.path()) == 1U,
                "vmdk compact failure cleans temp file");
            check(snapshot_file_bytes(path) == patched,
                "vmdk compact failure leaves original file untouched");
            img_instance_close(&io);
        }
    }
}

void test_resize()
{
    constexpr std::uint32_t kPrimaryGtOffset = 27U * kSector;

    {
        TempDir dir("vmdk-resize-sparse");
        const std::string path = (dir.path() / "disk.vmdk").string();
        img_instance io{};
        vmdk_file_info info{};
        vmdk_descriptor descriptor{};
        vmdk_repair_result repair{};
        const std::vector<std::uint8_t> grain0 = make_pattern(0x71U, static_cast<std::size_t>(kGrainBytes));
        const std::vector<std::uint8_t> partial = make_pattern(0x82U, 1234U);

        check(open_vmdk(path, IMG_OPEN_FLAG_MUST_CREATE, kSmallSize, &io) == IMG_STATUS_OK,
            "vmdk resize creates monolithicSparse image");
        check(write_bytes(&io, 0U, grain0.data(), grain0.size()) &&
                  write_bytes(&io, kGrainBytes + 100U, partial.data(), partial.size()) &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk resize seeds sparse data");
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK, "vmdk resize initial info");
        const std::uint32_t cid_before = info.cid;

        check(img_instance_resize(&io, 0U) == IMG_STATUS_INVALID_ARGUMENT &&
                  img_instance_resize(&io, 513U) == IMG_STATUS_INVALID_ARGUMENT &&
                  img_instance_resize(&io, kSmallSize + 1U) == IMG_STATUS_INVALID_ARGUMENT,
            "vmdk resize rejects zero and unaligned sizes");
        check(io.io.size_bytes == kSmallSize &&
                  vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.capacity_sectors == 2048U &&
                  read_bytes(&io, 0U, static_cast<std::size_t>(kGrainBytes)) == grain0,
            "vmdk rejected resize keeps size and data");

        check(img_instance_resize(&io, 2ULL * 1024ULL * 1024ULL) == IMG_STATUS_OK &&
                  io.io.size_bytes == 2ULL * 1024ULL * 1024ULL,
            "vmdk monolithicSparse grow to 2 MiB succeeds");
        check(read_u64_file(path, VMDK_HEADER_OFFSET_CAPACITY) == 4096U &&
                  parse_disk_descriptor(path, true, &descriptor) &&
                  descriptor.extents[0].size_sectors == 4096U &&
                  descriptor.cid == cid_before,
            "vmdk resize updates header capacity and embedded descriptor");
        check(read_bytes(&io, 0U, static_cast<std::size_t>(kGrainBytes)) == grain0 &&
                  read_bytes(&io, kGrainBytes + 100U, partial.size()) == partial,
            "vmdk resize preserves old data on grow");
        check(all_equal(read_bytes(&io, kSmallSize, 65536U), 0U) &&
                  all_equal(read_bytes(&io, 2ULL * 1024ULL * 1024ULL - 4096U, 4096U), 0U),
            "vmdk resize new region reads zero");
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.capacity_sectors == 4096U &&
                  info.size_bytes == 2ULL * 1024ULL * 1024ULL &&
                  info.cid == cid_before,
            "vmdk resize info after grow");
        check(vmdk_file_check_and_repair(&io, 0U, &repair) == IMG_STATUS_OK,
            "vmdk resize grow metadata valid");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk resize grow flush");
        img_instance_close(&io);

        check(open_vmdk(path, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK &&
                  io.io.size_bytes == 2ULL * 1024ULL * 1024ULL,
            "vmdk reopens grown image");
        check(read_bytes(&io, 0U, static_cast<std::size_t>(kGrainBytes)) == grain0 &&
                  all_equal(read_bytes(&io, kSmallSize, 4096U), 0U),
            "vmdk grown image data persists after reopen");

        check(img_instance_resize(&io, 40ULL * 1024ULL * 1024ULL) == IMG_STATUS_OK &&
                  vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.gt_count == 2U &&
                  info.capacity_sectors == 81920U,
            "vmdk resize grows across grain table boundary");
        check(read_u64_file(path, VMDK_HEADER_OFFSET_CAPACITY) == 81920U &&
                  parse_disk_descriptor(path, true, &descriptor) &&
                  descriptor.extents[0].size_sectors == 81920U,
            "vmdk resize boundary descriptor and header capacity");
        check(read_bytes(&io, 0U, static_cast<std::size_t>(kGrainBytes)) == grain0 &&
                  all_equal(read_bytes(&io, 30ULL * 1024ULL * 1024ULL, 4096U), 0U),
            "vmdk resize boundary keeps old data and zero-fills new region");
        check(vmdk_file_check_and_repair(&io, 0U, &repair) == IMG_STATUS_OK,
            "vmdk resize boundary metadata valid");

        check(img_instance_resize(&io, 1ULL * 1024ULL * 1024ULL * 1024ULL) == IMG_STATUS_OK &&
                  vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.gt_count == 32U &&
                  info.grain_offset_sectors == 384U &&
                  read_u64_file(path, VMDK_HEADER_OFFSET_OVERHEAD) == 384U,
            "vmdk resize to 1 GiB relocates metadata to new grain offset");
        check(read_bytes(&io, 0U, static_cast<std::size_t>(kGrainBytes)) == grain0 &&
                  all_equal(read_bytes(&io, 512ULL * 1024ULL * 1024ULL, 4096U), 0U) &&
                  vmdk_file_check_and_repair(&io, 0U, &repair) == IMG_STATUS_OK,
            "vmdk resize 1 GiB keeps old data and is structurally valid");
        img_instance_close(&io);

        check(open_vmdk(path, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK &&
                  io.io.size_bytes == 1ULL * 1024ULL * 1024ULL * 1024ULL &&
                  read_bytes(&io, kGrainBytes + 100U, partial.size()) == partial,
            "vmdk reopens resized 1 GiB image");
        img_instance_close(&io);
    }

    {
        TempDir dir("vmdk-resize-shrink");
        const std::string path = (dir.path() / "disk.vmdk").string();
        img_instance io{};
        vmdk_file_info info{};
        vmdk_descriptor descriptor{};
        vmdk_repair_result repair{};
        const std::vector<std::uint8_t> grain0 = make_pattern(0xA1U, static_cast<std::size_t>(kGrainBytes));
        const std::vector<std::uint8_t> grain1 = make_pattern(0xB2U, static_cast<std::size_t>(kGrainBytes));
        const std::vector<std::uint8_t> grain15 = make_pattern(0xC3U, static_cast<std::size_t>(kGrainBytes));

        check(open_vmdk(path, IMG_OPEN_FLAG_MUST_CREATE, kSmallSize, &io) == IMG_STATUS_OK &&
                  write_bytes(&io, 0U, grain0.data(), grain0.size()) &&
                  write_bytes(&io, kGrainBytes, grain1.data(), grain1.size()) &&
                  write_bytes(&io, 15U * kGrainBytes, grain15.data(), grain15.size()) &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk resize shrink seeds data");
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK, "vmdk shrink initial info");
        const std::uint64_t host_before = info.host_size_bytes;

        check(img_instance_resize(&io, 512ULL * 1024ULL) == IMG_STATUS_OK &&
                  io.io.size_bytes == 512ULL * 1024ULL &&
                  vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.capacity_sectors == 1024U &&
                  info.host_size_bytes < host_before,
            "vmdk monolithicSparse shrink to 512 KiB succeeds");
        check(read_u64_file(path, VMDK_HEADER_OFFSET_CAPACITY) == 1024U &&
                  parse_disk_descriptor(path, true, &descriptor) &&
                  descriptor.extents[0].size_sectors == 1024U,
            "vmdk shrink updates header and descriptor capacity");
        check(read_bytes(&io, 0U, static_cast<std::size_t>(kGrainBytes)) == grain0 &&
                  read_bytes(&io, kGrainBytes, static_cast<std::size_t>(kGrainBytes)) == grain1,
            "vmdk shrink preserves visible data");
        {
            std::uint8_t probe = 0U;

            check(byteio_read_at(&io.io, 512ULL * 1024ULL, &probe, 1U) == BYTEIO_STATUS_OUT_OF_RANGE,
                "vmdk shrink hides truncated tail");
        }
        check(vmdk_file_check_and_repair(&io, 0U, &repair) == IMG_STATUS_OK,
            "vmdk shrink metadata valid");

        check(img_instance_resize(&io, kSmallSize) == IMG_STATUS_OK &&
                  all_equal(read_bytes(&io, 15U * kGrainBytes, 4096U), 0U) &&
                  read_bytes(&io, 0U, static_cast<std::size_t>(kGrainBytes)) == grain0 &&
                  read_bytes(&io, kGrainBytes, static_cast<std::size_t>(kGrainBytes)) == grain1,
            "vmdk regrow does not resurrect discarded tail data");

        check(img_instance_resize(&io, 200ULL * kSector) == IMG_STATUS_OK &&
                  io.io.size_bytes == 200ULL * kSector &&
                  vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.capacity_sectors == 200U,
            "vmdk shrink to non-grain-aligned capacity succeeds");
        check(read_bytes(&io, 0U, static_cast<std::size_t>(kGrainBytes)) == grain0 &&
                  read_bytes(&io, kGrainBytes, 72U * kSector) ==
                      slice_bytes(grain1, 0U, 72U * kSector),
            "vmdk partial-grain shrink preserves visible prefix");
        check(img_instance_resize(&io, kSmallSize) == IMG_STATUS_OK,
            "vmdk regrow from partial-grain shrink");
        check(slice_bytes(
                  read_bytes(&io, kGrainBytes, static_cast<std::size_t>(kGrainBytes)),
                  0U,
                  72U * kSector) == slice_bytes(grain1, 0U, 72U * kSector) &&
                  all_equal(
                      slice_bytes(
                          read_bytes(&io, kGrainBytes, static_cast<std::size_t>(kGrainBytes)),
                          72U * kSector,
                          kGrainBytes - 72U * kSector),
                      0U),
            "vmdk regrow zeroes hidden tail of last partial grain");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk resize shrink flush");
        img_instance_close(&io);

        check(open_vmdk(path, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK &&
                  io.io.size_bytes == kSmallSize &&
                  read_bytes(&io, 0U, static_cast<std::size_t>(kGrainBytes)) == grain0,
            "vmdk reopens resized-shrunk image");
        img_instance_close(&io);
    }

    {
        TempDir dir("vmdk-resize-errors");
        const std::string path = (dir.path() / "disk.vmdk").string();
        img_instance io{};
        vmdk_file_info info{};
        const std::vector<std::uint8_t> grain = make_pattern(0xD4U, static_cast<std::size_t>(kGrainBytes));

        check(open_vmdk(path, IMG_OPEN_FLAG_MUST_CREATE, kSmallSize, &io) == IMG_STATUS_OK &&
                  write_bytes(&io, 0U, grain.data(), grain.size()) &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk resize error setup");
        const std::vector<std::uint8_t> before = snapshot_file_bytes(path);

        check(img_instance_resize(&io, UINT64_C(1) << 63) == IMG_STATUS_UNSUPPORTED,
            "vmdk resize rejects capacity that cannot fit metadata layout");
        check(io.io.size_bytes == kSmallSize &&
                  vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.capacity_sectors == 2048U &&
                  snapshot_file_bytes(path) == before &&
                  read_bytes(&io, 0U, static_cast<std::size_t>(kGrainBytes)) == grain,
            "vmdk unsupported resize keeps size, data and file");
        img_instance_close(&io);

        check(open_vmdk(path, IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY, 0U, &io) ==
                  IMG_STATUS_OK,
            "vmdk opens resize image read-only");
        check(img_instance_resize(&io, 2ULL * 1024ULL * 1024ULL) == IMG_STATUS_UNSUPPORTED &&
                  img_instance_resize(&io, kSmallSize) == IMG_STATUS_UNSUPPORTED &&
                  io.io.size_bytes == kSmallSize,
            "vmdk resize rejects read-only image");
        img_instance_close(&io);
        check(snapshot_file_bytes(path) == before,
            "vmdk read-only resize leaves file unchanged");

        {
            TempDir fail_dir("vmdk-resize-failure");
            const std::string fail_path = (fail_dir.path() / "disk.vmdk").string();
            const std::vector<std::uint8_t> invalid_gte = { 0xf0U, 0xffU, 0xffU, 0xffU };
            std::vector<std::uint8_t> patched;

            check(open_vmdk(fail_path, IMG_OPEN_FLAG_MUST_CREATE, kSmallSize, &io) == IMG_STATUS_OK &&
                      write_bytes(&io, 0U, grain.data(), grain.size()) &&
                      byteio_flush(&io.io) == BYTEIO_STATUS_OK &&
                      patch_bytes(fail_path, 27U * kSector + 4U, invalid_gte.data(), invalid_gte.size()),
                "vmdk resize failure setup");
            patched = snapshot_file_bytes(fail_path);
            check(img_instance_resize(&io, 2ULL * 1024ULL * 1024ULL) == IMG_STATUS_LAYOUT_ERROR &&
                      io.io.size_bytes == kSmallSize &&
                      vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                      info.capacity_sectors == 2048U,
                "vmdk resize failure keeps logical capacity");
            check(!has_temp_file(fail_dir.path()) &&
                      regular_file_count(fail_dir.path()) == 1U &&
                      snapshot_file_bytes(fail_path) == patched,
                "vmdk resize failure cleans temp and leaves image unchanged");
            img_instance_close(&io);
        }
    }

    {
        TempFile file("vmdk-resize-zeroed", ".vmdk");
        img_instance io{};
        vmdk_file_info info{};
        const std::vector<std::uint8_t> grain = make_pattern(0xE5U, static_cast<std::size_t>(kGrainBytes));

        check(open_vmdk_options_zeroed(
                  file.text(),
                  IMG_OPEN_FLAG_MUST_CREATE,
                  VMDK_SUBFORMAT_MONOLITHIC_SPARSE,
                  kSmallSize,
                  1U,
                  &io) == IMG_STATUS_OK &&
                  write_bytes(&io, 0U, grain.data(), grain.size()) &&
                  byteio_fill_range(&io.io, kGrainBytes, kGrainBytes, 0U) == BYTEIO_STATUS_OK &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk resize zeroed setup");
        check(img_instance_resize(&io, 2ULL * 1024ULL * 1024ULL) == IMG_STATUS_OK,
            "vmdk resize zeroed-grain image grows");
        check(read_u32_file(file.text(), kPrimaryGtOffset) == 128U &&
                  read_u32_file(file.text(), kPrimaryGtOffset + 4U) == 1U &&
                  read_bytes(&io, 0U, static_cast<std::size_t>(kGrainBytes)) == grain &&
                  all_equal(read_bytes(&io, kGrainBytes, 4096U), 0U) &&
                  all_equal(read_bytes(&io, kSmallSize, 4096U), 0U),
            "vmdk resize zeroed-grain preserves GTE=1 and zero semantics");
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK &&
                  info.sparse_version == 2U &&
                  info.sparse_flags == 7U,
            "vmdk resize zeroed-grain header options preserved");
        img_instance_close(&io);
    }

    {
        TempDir dir("vmdk-resize-diff");
        const std::string base = (dir.path() / "base.vmdk").string();
        const std::string child = (dir.path() / "child.vmdk").string();
        img_instance io{};
        const std::vector<std::uint8_t> base_pattern =
            make_pattern(0x41U, static_cast<std::size_t>(kSmallSize));
        const std::vector<std::uint8_t> patch = make_pattern(0x55U, 64U);

        check(open_vmdk(base, IMG_OPEN_FLAG_MUST_CREATE, kSmallSize, &io) == IMG_STATUS_OK &&
                  write_bytes(&io, 0U, base_pattern.data(), base_pattern.size()) &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk resize diff writes parent");
        img_instance_close(&io);
        const std::vector<std::uint8_t> base_before = snapshot_file_bytes(base);

        check(create_child_image(
                  child,
                  base,
                  kSmallSize,
                  VMDK_PARENT_LINK_QEMU_VMWARE,
                  &io) == IMG_STATUS_OK &&
                  write_bytes(&io, kGrainBytes + 10U, patch.data(), patch.size()) &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk resize diff creates and seeds child");
        const std::vector<std::uint8_t> child_before = snapshot_file_bytes(child);

        check(img_instance_resize(&io, kSmallSize) == IMG_STATUS_OK &&
                  io.io.size_bytes == kSmallSize,
            "vmdk diff resize to same size returns OK");
        check(img_instance_resize(&io, 2ULL * 1024ULL * 1024ULL) == IMG_STATUS_UNSUPPORTED &&
                  img_instance_resize(&io, 512ULL * 1024ULL) == IMG_STATUS_UNSUPPORTED &&
                  io.io.size_bytes == kSmallSize,
            "vmdk diff resize with size change returns UNSUPPORTED");
        check(read_bytes(&io, 0U, 4096U) == slice_bytes(base_pattern, 0U, 4096U) &&
                  read_bytes(&io, kGrainBytes + 10U, patch.size()) == patch &&
                  snapshot_file_bytes(child) == child_before,
            "vmdk rejected diff resize keeps data and child file");
        img_instance_close(&io);
        check(snapshot_file_bytes(base) == base_before,
            "vmdk diff resize leaves parent unchanged");
    }

    {
        TempDir dir("vmdk-resize-flat");
        const std::string main = (dir.path() / "flat.vmdk").string();
        const std::string flat = (dir.path() / "flat-flat.vmdk").string();
        img_instance io{};
        vmdk_descriptor descriptor{};
        vmdk_repair_result repair{};
        const std::vector<std::uint8_t> head = make_pattern(0x61U, 4096U);
        const std::vector<std::uint8_t> tail = make_pattern(0x72U, 4096U);

        check(open_vmdk_options(
                  main,
                  IMG_OPEN_FLAG_MUST_CREATE,
                  VMDK_SUBFORMAT_MONOLITHIC_FLAT,
                  512U * 1024U,
                  0U,
                  &io) == IMG_STATUS_OK &&
                  write_bytes(&io, 0U, head.data(), head.size()) &&
                  write_bytes(&io, 512ULL * 1024ULL - 4096U, tail.data(), tail.size()) &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
            "vmdk resize creates and seeds monolithicFlat");
        check(img_instance_resize(&io, 1024ULL * 1024ULL) == IMG_STATUS_OK &&
                  io.io.size_bytes == 1024ULL * 1024ULL &&
                  file_size_of(flat) == 1024ULL * 1024ULL,
            "vmdk monolithicFlat grow succeeds");
        check(parse_disk_descriptor(main, false, &descriptor) &&
                  descriptor.extents[0].size_sectors == 2048U &&
                  descriptor.extents[0].has_offset != 0,
            "vmdk monolithicFlat grow updates descriptor");
        check(read_bytes(&io, 0U, head.size()) == head &&
                  read_bytes(&io, 512ULL * 1024ULL - 4096U, tail.size()) == tail &&
                  all_equal(read_bytes(&io, 512ULL * 1024ULL, 4096U), 0U) &&
                  vmdk_file_check_and_repair(&io, 0U, &repair) == IMG_STATUS_OK,
            "vmdk monolithicFlat grow preserves data and zeroes new region");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk monolithicFlat grow flush");
        img_instance_close(&io);

        check(open_vmdk(main, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK &&
                  io.io.size_bytes == 1024ULL * 1024ULL &&
                  read_bytes(&io, 0U, head.size()) == head,
            "vmdk reopens grown monolithicFlat");
        check(img_instance_resize(&io, 256ULL * 1024ULL) == IMG_STATUS_OK &&
                  io.io.size_bytes == 256ULL * 1024ULL &&
                  file_size_of(flat) == 256ULL * 1024ULL,
            "vmdk monolithicFlat shrink succeeds");
        {
            std::uint8_t probe = 0U;

            check(parse_disk_descriptor(main, false, &descriptor) &&
                      descriptor.extents[0].size_sectors == 512U &&
                      read_bytes(&io, 0U, head.size()) == head &&
                      byteio_read_at(&io.io, 256ULL * 1024ULL, &probe, 1U) == BYTEIO_STATUS_OUT_OF_RANGE,
                "vmdk monolithicFlat shrink updates descriptor and hides tail");
        }
        check(img_instance_resize(&io, 0U) == IMG_STATUS_INVALID_ARGUMENT &&
                  img_instance_resize(&io, 513U) == IMG_STATUS_INVALID_ARGUMENT &&
                  io.io.size_bytes == 256ULL * 1024ULL,
            "vmdk monolithicFlat rejects invalid resize sizes");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk monolithicFlat shrink flush");
        img_instance_close(&io);

        check(open_vmdk(main, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK &&
                  io.io.size_bytes == 256ULL * 1024ULL &&
                  read_bytes(&io, 0U, head.size()) == head,
            "vmdk reopens shrunk monolithicFlat");
        check(img_instance_resize(&io, 512ULL * 1024ULL) == IMG_STATUS_OK,
            "vmdk monolithicFlat regrows");
        img_instance_close(&io);

        check(open_vmdk(main, IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY, 0U, &io) ==
                  IMG_STATUS_OK,
            "vmdk opens monolithicFlat read-only for resize");
        check(img_instance_resize(&io, 1024ULL * 1024ULL) == IMG_STATUS_UNSUPPORTED &&
                  img_instance_resize(&io, 512ULL * 1024ULL) == IMG_STATUS_UNSUPPORTED,
            "vmdk monolithicFlat read-only resize rejected");
        img_instance_close(&io);
    }

    {
        TempDir dir("vmdk-resize-split");
        img_instance io{};
        const std::string split_sparse = (dir.path() / "split.vmdk").string();
        const std::string split_flat = (dir.path() / "splitflat.vmdk").string();

        {
            const std::vector<std::uint8_t> split_pattern = make_pattern(0x11U, 4096U);

            check(open_vmdk_options(
                      split_sparse,
                      IMG_OPEN_FLAG_MUST_CREATE,
                      VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_SPARSE,
                      kSmallSize,
                      512U * 1024U,
                      &io) == IMG_STATUS_OK &&
                      write_bytes(&io, 0U, split_pattern.data(), split_pattern.size()) &&
                      byteio_flush(&io.io) == BYTEIO_STATUS_OK,
                "vmdk resize creates split sparse");
        }
        {
            std::map<std::string, std::vector<std::uint8_t>> snapshot;

            check(snapshot_directory(dir.path(), &snapshot), "vmdk resize snapshots split sparse");
            check(img_instance_resize(&io, 2ULL * 1024ULL * 1024ULL) == IMG_STATUS_UNSUPPORTED &&
                      img_instance_resize(&io, 512ULL * 1024ULL) == IMG_STATUS_UNSUPPORTED &&
                      img_instance_resize(&io, kSmallSize) == IMG_STATUS_OK &&
                      io.io.size_bytes == kSmallSize,
                "vmdk split sparse only accepts same-size resize");
            check(verify_snapshot_unchanged(dir.path(), snapshot),
                "vmdk split sparse rejected resize leaves files unchanged");
        }
        img_instance_close(&io);

        check(open_vmdk_options(
                  split_flat,
                  IMG_OPEN_FLAG_MUST_CREATE,
                  VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_FLAT,
                  kSmallSize,
                  512U * 1024U,
                  &io) == IMG_STATUS_OK,
            "vmdk resize creates split flat");
        {
            std::map<std::string, std::vector<std::uint8_t>> snapshot;

            check(snapshot_directory(dir.path(), &snapshot), "vmdk resize snapshots split flat");
            check(img_instance_resize(&io, 2ULL * 1024ULL * 1024ULL) == IMG_STATUS_UNSUPPORTED &&
                      img_instance_resize(&io, 512ULL * 1024ULL) == IMG_STATUS_UNSUPPORTED &&
                      img_instance_resize(&io, kSmallSize) == IMG_STATUS_OK &&
                      io.io.size_bytes == kSmallSize,
                "vmdk split flat only accepts same-size resize");
            check(verify_snapshot_unchanged(dir.path(), snapshot),
                "vmdk split flat rejected resize leaves files unchanged");
        }
        img_instance_close(&io);
    }
}
} // namespace

int main()
{
    test_descriptor();
    check_exclusive_create(open_vmdk);
    test_descriptor_parser();
    test_creation_boundaries();
    test_io_and_sparse_semantics();
    test_standard_layouts_and_open_existing();
    test_invalid_images();
    test_descriptor_corruptions();
    test_gd_gt_corruptions();
    test_monolithic_flat();
    test_split_sparse();
    test_split_sparse_2047mib();
    test_split_flat();
    test_options_validation();
    test_descriptor_multi_and_security();
    test_qemu_padded_descriptors();
    test_parent_child_qemu_cow();
    test_parent_child_standalone_and_qemu_external();
    test_parent_child_multilevel_and_cid_invalidation();
    test_parent_child_virtualbox();
    test_parent_child_errors_limits_and_creation();
    test_safe_repair();
    test_open_result_matrix();
    test_zeroed_grain();
    test_capability_boundaries();
    test_discard_sparse_base();
    test_discard_child();
    test_compact();
    test_resize();
    return test_report();
}
