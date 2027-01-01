#include "test_util.h"

#include "api.h"

#include <img/img_plugin.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

extern "C" const img_plugin_desc* yumedisk_img_plugin_entry(void);

namespace {

constexpr std::uint64_t kDefaultCluster = 65536U;
constexpr std::uint64_t kDiskSize = 4ULL * 1024ULL * 1024ULL;

std::uint16_t be16(const std::uint8_t* p)
{
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[0]) << 8) | p[1]);
}

std::uint32_t be32(const std::uint8_t* p)
{
    return (static_cast<std::uint32_t>(p[0]) << 24) |
           (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) |
           static_cast<std::uint32_t>(p[3]);
}

std::uint64_t be64(const std::uint8_t* p)
{
    return (static_cast<std::uint64_t>(be32(p)) << 32) | be32(p + 4);
}

void put_be16(std::uint8_t* p, std::uint16_t v)
{
    p[0] = static_cast<std::uint8_t>(v >> 8);
    p[1] = static_cast<std::uint8_t>(v & 0xffU);
}

void put_be32(std::uint8_t* p, std::uint32_t v)
{
    p[0] = static_cast<std::uint8_t>(v >> 24);
    p[1] = static_cast<std::uint8_t>((v >> 16) & 0xffU);
    p[2] = static_cast<std::uint8_t>((v >> 8) & 0xffU);
    p[3] = static_cast<std::uint8_t>(v & 0xffU);
}

void put_be64(std::uint8_t* p, std::uint64_t v)
{
    put_be32(p, static_cast<std::uint32_t>(v >> 32));
    put_be32(p + 4, static_cast<std::uint32_t>(v & 0xffffffffU));
}

struct RawHeader {
    std::uint32_t magic{0};
    std::uint32_t version{0};
    std::uint64_t backing_offset{0};
    std::uint32_t backing_size{0};
    std::uint32_t cluster_bits{0};
    std::uint64_t virtual_size{0};
    std::uint32_t crypt_method{0};
    std::uint32_t l1_size{0};
    std::uint64_t l1_offset{0};
    std::uint64_t rt_offset{0};
    std::uint32_t rt_clusters{0};
    std::uint32_t nb_snapshots{0};
    std::uint64_t snapshots_offset{0};
    std::uint64_t incompat{0};
    std::uint64_t compat{0};
    std::uint64_t autoclear{0};
    std::uint32_t refcount_order{0};
    std::uint32_t header_length{0};
    std::uint8_t compression_type{0};

    std::uint64_t cluster_size() const { return 1ULL << cluster_bits; }
    std::uint64_t l2_entries() const { return cluster_size() / 8U; }
    std::uint64_t refcount_block_entries() const { return cluster_size() / 2U; }
    std::uint64_t refcount_table_entries() const { return cluster_size() / 8U; }
};

bool read_raw_header(const std::string& path, RawHeader* h)
{
    std::uint8_t raw[112];

    if (!read_file_at(path, 0U, raw, sizeof(raw))) {
        return false;
    }
    h->magic = be32(raw + 0);
    h->version = be32(raw + 4);
    h->backing_offset = be64(raw + 8);
    h->backing_size = be32(raw + 16);
    h->cluster_bits = be32(raw + 20);
    h->virtual_size = be64(raw + 24);
    h->crypt_method = be32(raw + 32);
    h->l1_size = be32(raw + 36);
    h->l1_offset = be64(raw + 40);
    h->rt_offset = be64(raw + 48);
    h->rt_clusters = be32(raw + 56);
    h->nb_snapshots = be32(raw + 60);
    h->snapshots_offset = be64(raw + 64);
    h->incompat = be64(raw + 72);
    h->compat = be64(raw + 80);
    h->autoclear = be64(raw + 88);
    h->refcount_order = be32(raw + 96);
    h->header_length = be32(raw + 100);
    h->compression_type = raw[104];
    return true;
}

bool patch_u8(const std::string& path, std::uint64_t offset, std::uint8_t value)
{
    return write_file_at(path, offset, &value, 1U);
}

bool patch_u32(const std::string& path, std::uint64_t offset, std::uint32_t value)
{
    std::uint8_t raw[4];
    put_be32(raw, value);
    return write_file_at(path, offset, raw, sizeof(raw));
}

bool patch_u64(const std::string& path, std::uint64_t offset, std::uint64_t value)
{
    std::uint8_t raw[8];
    put_be64(raw, value);
    return write_file_at(path, offset, raw, sizeof(raw));
}

bool read_u64_at(const std::string& path, std::uint64_t offset, std::uint64_t* value)
{
    std::uint8_t raw[8];

    if (!read_file_at(path, offset, raw, sizeof(raw))) {
        return false;
    }
    *value = be64(raw);
    return true;
}

bool write_u64_at(const std::string& path, std::uint64_t offset, std::uint64_t value)
{
    std::uint8_t raw[8];
    put_be64(raw, value);
    return write_file_at(path, offset, raw, sizeof(raw));
}

bool get_l1(const std::string& path, const RawHeader& h, std::uint64_t index, std::uint64_t* value)
{
    return read_u64_at(path, h.l1_offset + index * 8U, value);
}

bool set_l1(const std::string& path, const RawHeader& h, std::uint64_t index, std::uint64_t value)
{
    return write_u64_at(path, h.l1_offset + index * 8U, value);
}

bool get_l2(const std::string& path, std::uint64_t l2_offset, std::uint64_t index, std::uint64_t* value)
{
    return read_u64_at(path, l2_offset + index * 8U, value);
}

bool set_l2(const std::string& path, std::uint64_t l2_offset, std::uint64_t index, std::uint64_t value)
{
    return write_u64_at(path, l2_offset + index * 8U, value);
}

constexpr std::uint64_t kL2OffsetMask = 0x00fffffffffffe00ULL;

struct L2Slot {
    bool has_l2{false};
    std::uint64_t l1_raw{0U};
    std::uint64_t l2_offset{0U};
    std::uint64_t l2_raw{0U};
};

bool read_l2_slot(
    const std::string& path,
    const RawHeader& h,
    std::uint64_t guest_cluster,
    L2Slot* slot)
{
    const std::uint64_t l1_index = guest_cluster / h.l2_entries();
    const std::uint64_t l2_index = guest_cluster % h.l2_entries();

    if (!get_l1(path, h, l1_index, &slot->l1_raw)) {
        return false;
    }
    slot->has_l2 = (slot->l1_raw & kL2OffsetMask) != 0U;
    slot->l2_offset = slot->l1_raw & kL2OffsetMask;
    slot->l2_raw = 0U;
    if (!slot->has_l2) {
        return true;
    }
    return get_l2(path, slot->l2_offset, l2_index, &slot->l2_raw);
}

bool set_guest_l2(
    const std::string& path,
    const RawHeader& h,
    std::uint64_t guest_cluster,
    std::uint64_t raw)
{
    L2Slot slot{};

    if (!read_l2_slot(path, h, guest_cluster, &slot) || !slot.has_l2) {
        return false;
    }
    return set_l2(path, slot.l2_offset, guest_cluster % h.l2_entries(), raw);
}

bool get_refcount(const std::string& path, const RawHeader& h, std::uint64_t cluster, std::uint16_t* value)
{
    const std::uint64_t per_block = h.refcount_block_entries();
    const std::uint64_t table_index = cluster / per_block;
    const std::uint64_t entry_index = cluster % per_block;
    std::uint64_t block_offset = 0U;
    std::uint8_t raw[2];

    if (!read_u64_at(path, h.rt_offset + table_index * 8U, &block_offset)) {
        return false;
    }
    if (block_offset == 0U) {
        *value = 0U;
        return true;
    }
    if (!read_file_at(path, block_offset + entry_index * 2U, raw, sizeof(raw))) {
        return false;
    }
    *value = be16(raw);
    return true;
}

bool set_refcount(const std::string& path, const RawHeader& h, std::uint64_t cluster, std::uint16_t value)
{
    const std::uint64_t per_block = h.refcount_block_entries();
    const std::uint64_t table_index = cluster / per_block;
    const std::uint64_t entry_index = cluster % per_block;
    std::uint64_t block_offset = 0U;
    std::uint8_t raw[2];

    if (!read_u64_at(path, h.rt_offset + table_index * 8U, &block_offset) || block_offset == 0U) {
        return false;
    }
    put_be16(raw, value);
    return write_file_at(path, block_offset + entry_index * 2U, raw, sizeof(raw));
}

img_status create_image(
    const std::string& path,
    std::uint64_t size_bytes,
    std::uint32_t cluster_size,
    std::uint32_t flags,
    img_instance* io)
{
    open_options options{};

    options.struct_size = static_cast<std::uint32_t>(sizeof(open_options));
    options.cluster_size = cluster_size;
    return open_with_options(
        path.c_str(),
        flags,
        512U,
        size_bytes,
        (cluster_size != 0U) ? &options : nullptr,
        io);
}

img_status open_default(const std::string& path, std::uint32_t flags, img_instance* io)
{
    return open_with_options(path.c_str(), flags, 512U, 0U, nullptr, io);
}

img_status probe_image(const std::string& path)
{
    img_instance io{};
    const img_status status = open_default(path, IMG_OPEN_FLAG_OPEN_EXISTING, &io);

    if (status == IMG_STATUS_OK) {
        img_instance_close(&io);
    }
    return status;
}

img_status open_plugin_result(
    const std::string& path,
    std::uint32_t flags,
    std::uint64_t size_bytes,
    img_instance* io,
    img_open_result* result)
{
    img_open_request request{};
    const img_plugin_desc* desc = yumedisk_img_plugin_entry();

    request.path = path.c_str();
    request.open_flags = flags;
    request.sector_size = 512U;
    request.create_size_bytes = size_bytes;
    result->struct_size = static_cast<std::uint32_t>(sizeof(*result));
    result->image_state = IMG_IMAGE_STATE_UNKNOWN;
    return desc->open(&request, io, result);
}

bool create_base(const TempFile& file, std::uint64_t size_bytes = kDiskSize)
{
    img_instance io{};
    const img_status status = create_image(
        file.text(),
        size_bytes,
        0U,
        IMG_OPEN_FLAG_MUST_CREATE,
        &io);

    if (status != IMG_STATUS_OK) {
        return false;
    }
    img_instance_close(&io);
    return true;
}

void close_if_open(img_instance* io)
{
    if (io->context != nullptr) {
        img_instance_close(io);
    }
}

struct CasePaths {
    std::filesystem::path directory;
    std::string prefix;
    int next_index{0};

    std::string next()
    {
        next_index += 1;
        return (directory / (prefix + std::to_string(next_index) + ".qcow2")).string();
    }
};

img_status create_overlay(
    const std::string& path,
    std::uint64_t size_bytes,
    std::uint32_t cluster_size,
    const std::string& backing_file,
    const std::string& backing_format,
    const std::string& backing_path,
    std::uint32_t flags,
    img_instance* io)
{
    open_options options{};

    options.struct_size = static_cast<std::uint32_t>(sizeof(open_options));
    options.cluster_size = cluster_size;
    options.backing_file = backing_file.empty() ? nullptr : backing_file.c_str();
    options.backing_format = backing_format.empty() ? nullptr : backing_format.c_str();
    options.backing_path = backing_path.empty() ? nullptr : backing_path.c_str();
    return open_with_options(
        path.c_str(),
        flags,
        512U,
        size_bytes,
        &options,
        io);
}

std::vector<std::uint8_t> bytes_of(const std::string& text)
{
    return std::vector<std::uint8_t>(text.begin(), text.end());
}

std::vector<std::uint8_t> read_whole_file(const std::string& path)
{
    const std::string text = read_text_file(path);

    return std::vector<std::uint8_t>(text.begin(), text.end());
}

bool write_whole_file(const std::string& path, const std::vector<std::uint8_t>& data)
{
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);

    if (!stream) {
        return false;
    }
    if (!data.empty()) {
        stream.write(
            reinterpret_cast<const char*>(data.data()),
            static_cast<std::streamsize>(data.size()));
    }
    stream.close();
    return !stream.fail();
}

void append_be32(std::vector<std::uint8_t>* out, std::uint32_t value)
{
    std::uint8_t raw[4];

    put_be32(raw, value);
    out->insert(out->end(), raw, raw + sizeof(raw));
}

void append_extension(
    std::vector<std::uint8_t>* out,
    std::uint32_t type,
    const std::vector<std::uint8_t>& data)
{
    std::size_t padded = (data.size() + 7U) & ~static_cast<std::size_t>(7U);

    append_be32(out, type);
    append_be32(out, static_cast<std::uint32_t>(data.size()));
    out->insert(out->end(), data.begin(), data.end());
    out->insert(out->end(), padded - data.size(), 0U);
}

bool craft_overlay(
    const std::string& template_path,
    const std::string& out_path,
    const std::vector<std::uint8_t>& backing_name,
    const std::vector<std::uint8_t>* backing_format,
    int format_copies,
    bool with_feature_table)
{
    std::vector<std::uint8_t> area;
    std::uint64_t backing_offset;

    if (!copy_file_to(template_path, out_path)) {
        return false;
    }
    for (int copy = 0; copy < format_copies; ++copy) {
        if (backing_format != nullptr) {
            append_extension(&area, 0xe2792acaU, *backing_format);
        }
    }
    if (with_feature_table) {
        std::vector<std::uint8_t> entry(48U, 0U);

        entry[0] = 0U;
        entry[1] = 0U;
        std::memcpy(entry.data() + 2U, "test feature", 12U);
        append_extension(&area, 0x6803f857U, entry);
    }
    append_extension(&area, 0U, {});
    backing_offset = 112U + static_cast<std::uint64_t>(area.size());
    area.insert(area.end(), backing_name.begin(), backing_name.end());
    if (backing_offset + backing_name.size() > 4096U) {
        return false;
    }
    if (!write_file_at(out_path, 112U, area)) {
        return false;
    }
    return patch_u64(out_path, 8U, backing_offset) &&
           patch_u32(out_path, 16U, static_cast<std::uint32_t>(backing_name.size()));
}

bool make_directory_link(const std::filesystem::path& link, const std::filesystem::path& target)
{
    std::error_code error;

    std::filesystem::create_directory_symlink(target, link, error);
    if (!error) {
        return true;
    }
#if defined(_WIN32)
    {
        const std::string command =
            "cmd.exe /c mklink /J \"" + link.string() + "\" \"" + target.string() + "\" >NUL 2>NUL";

        return std::system(command.c_str()) == 0 && std::filesystem::exists(link);
    }
#else
    return false;
#endif
}

bool make_file_link(const std::filesystem::path& link, const std::filesystem::path& target)
{
    std::error_code error;

    std::filesystem::create_symlink(target, link, error);
    return !error;
}

void test_plugin_descriptor()
{
    const img_plugin_desc* desc = yumedisk_img_plugin_entry();

    check(desc != nullptr, "qcow2 plugin returns a descriptor");
    if (desc == nullptr) {
        return;
    }
    check(desc->abi_version == IMG_PLUGIN_ABI_VERSION, "qcow2 plugin ABI version");
    check(desc->struct_size == sizeof(img_plugin_desc), "qcow2 plugin descriptor size");
    check(desc->extension_count == 1U, "qcow2 plugin declares one extension");
    check(desc->extensions != nullptr && std::strcmp(desc->extensions[0], ".qcow2") == 0,
          "qcow2 plugin declares .qcow2");
    check(desc->open != nullptr, "qcow2 plugin has open function");
}

void test_create_layout_and_options()
{
    TempFile file("qcow2-create", ".qcow2");
    img_instance io{};
    RawHeader h{};
    std::uint8_t header_area[128];
    std::uint64_t table_entry = 0U;

    check(
        create_image(file.text(), kDiskSize, 0U, IMG_OPEN_FLAG_MUST_CREATE, &io) == IMG_STATUS_OK,
        "qcow2 creates default standalone v3 image");
    check(io.io.size_bytes == kDiskSize, "qcow2 created logical size");
    img_instance_close(&io);

    check(read_raw_header(file.text(), &h), "qcow2 reads created raw header");
    check(h.magic == 0x514649fbU && h.version == 3U, "qcow2 v3 magic and version");
    check(h.backing_offset == 0U && h.backing_size == 0U, "qcow2 no backing fields");
    check(h.cluster_bits == 16U, "qcow2 default cluster bits is 16");
    check(h.virtual_size == kDiskSize, "qcow2 header virtual size");
    check(h.crypt_method == 0U, "qcow2 header crypt method 0");
    check(h.l1_size == 1U, "qcow2 header l1 size");
    check(h.l1_offset == 3U * kDefaultCluster, "qcow2 header l1 offset");
    check(h.rt_offset == kDefaultCluster && h.rt_clusters == 1U, "qcow2 header refcount table location");
    check(h.nb_snapshots == 0U && h.snapshots_offset == 0U, "qcow2 no snapshots");
    check(h.incompat == 0U && h.compat == 0U && h.autoclear == 0U, "qcow2 feature masks zero");
    check(h.refcount_order == 4U, "qcow2 refcount order 4");
    check(h.header_length == 112U, "qcow2 header length 112");
    check(h.compression_type == 0U, "qcow2 compression type 0");
    check(file_size_of(file.text()) == 4U * kDefaultCluster, "qcow2 created host file size");

    check(read_file_at(file.text(), 0U, header_area, sizeof(header_area)), "qcow2 reads first cluster area");
    {
        bool padding_zero = true;
        bool end_zero = true;
        bool tail_zero = true;

        for (std::size_t i = 105U; i < 112U; ++i) {
            padding_zero = padding_zero && header_area[i] == 0U;
        }
        for (std::size_t i = 112U; i < 120U; ++i) {
            end_zero = end_zero && header_area[i] == 0U;
        }
        for (std::size_t i = 120U; i < sizeof(header_area); ++i) {
            tail_zero = tail_zero && header_area[i] == 0U;
        }
        check(padding_zero, "qcow2 header padding zero");
        check(end_zero, "qcow2 explicit END extension zero");
        check(tail_zero, "qcow2 header cluster tail zero");
    }
    check(read_u64_at(file.text(), kDefaultCluster, &table_entry), "qcow2 reads refcount table entry");
    check(table_entry == 2U * kDefaultCluster, "qcow2 refcount table points to cluster 2");
    {
        std::uint16_t value = 0U;

        for (std::uint64_t cluster = 0U; cluster < 4U; ++cluster) {
            check(get_refcount(file.text(), h, cluster, &value) && value == 1U,
                  "qcow2 metadata cluster refcount is 1");
        }
        check(get_refcount(file.text(), h, 4U, &value) && value == 0U,
              "qcow2 free cluster refcount is 0");
    }
    {
        std::uint64_t l1_entry = 1U;

        check(get_l1(file.text(), h, 0U, &l1_entry) && l1_entry == 0U, "qcow2 blank L1 is unallocated");
    }

    {
        const std::uint32_t clusters[] = { 512U, 4096U, 1048576U, 2097152U };

        for (std::uint32_t cluster : clusters) {
            TempFile sized("qcow2-cluster-size", ".qcow2");
            RawHeader sh{};
            img_instance sized_io{};

            check(
                create_image(sized.text(), 1024ULL * 1024ULL, cluster, IMG_OPEN_FLAG_MUST_CREATE, &sized_io) ==
                    IMG_STATUS_OK,
                "qcow2 creates image for cluster size " + std::to_string(cluster));
            img_instance_close(&sized_io);
            check(read_raw_header(sized.text(), &sh), "qcow2 reads cluster size header");
            check(sh.cluster_bits >= 9U && sh.cluster_bits <= 21U && sh.cluster_size() == cluster,
                  "qcow2 cluster bits match option " + std::to_string(cluster));
            check(file_size_of(sized.text()) == 4U * cluster,
                  "qcow2 planned file size for cluster size " + std::to_string(cluster));
            check(probe_image(sized.text()) == IMG_STATUS_OK,
                  "qcow2 reopens image with cluster size " + std::to_string(cluster));
        }
    }

    {
        TempFile zero_option("qcow2-zero-option", ".qcow2");
        open_options options{};
        img_instance zero_io{};
        RawHeader zh{};

        options.struct_size = static_cast<std::uint32_t>(sizeof(open_options));
        options.cluster_size = 0U;
        check(
            open_with_options(
                zero_option.text().c_str(),
                IMG_OPEN_FLAG_MUST_CREATE,
                512U,
                kDiskSize,
                &options,
                &zero_io) == IMG_STATUS_OK,
            "qcow2 options cluster_size 0 selects default");
        img_instance_close(&zero_io);
        check(read_raw_header(zero_option.text(), &zh) && zh.cluster_bits == 16U,
              "qcow2 options cluster_size 0 uses 64 KiB");
    }

    for (std::uint32_t bad_cluster : { 256U, 768U, 4194304U }) {
        TempFile bad("qcow2-bad-cluster", ".qcow2");
        img_instance bad_io{};

        check(
            create_image(bad.text(), kDiskSize, bad_cluster, IMG_OPEN_FLAG_MUST_CREATE, &bad_io) ==
                IMG_STATUS_INVALID_ARGUMENT,
            "qcow2 rejects invalid cluster size " + std::to_string(bad_cluster));
        check(!std::filesystem::exists(bad.path()), "qcow2 invalid cluster option does not create file");
    }
    {
        TempFile bad_struct("qcow2-bad-struct", ".qcow2");
        open_options options{};
        img_instance bad_io{};

        options.struct_size = 4U;
        options.cluster_size = 512U;
        check(
            open_with_options(
                bad_struct.text().c_str(),
                IMG_OPEN_FLAG_MUST_CREATE,
                512U,
                kDiskSize,
                &options,
                &bad_io) == IMG_STATUS_INVALID_ARGUMENT,
            "qcow2 rejects mismatched options struct size");
        check(!std::filesystem::exists(bad_struct.path()), "qcow2 bad options struct does not create file");
    }

    for (std::uint64_t bad_size : { 0ULL, 511ULL, 513ULL, 1000ULL }) {
        TempFile bad("qcow2-bad-size", ".qcow2");
        img_instance bad_io{};

        check(
            create_image(bad.text(), bad_size, 0U, IMG_OPEN_FLAG_MUST_CREATE, &bad_io) ==
                IMG_STATUS_INVALID_ARGUMENT,
            "qcow2 rejects invalid create size " + std::to_string(bad_size));
        check(!std::filesystem::exists(bad.path()), "qcow2 invalid size does not create file");
    }
    {
        TempFile oversize("qcow2-oversize", ".qcow2");
        img_instance over_io{};

        check(
            create_image(
                oversize.text(),
                (128ULL << 30) + 512ULL,
                512U,
                IMG_OPEN_FLAG_MUST_CREATE,
                &over_io) == IMG_STATUS_INVALID_ARGUMENT,
            "qcow2 rejects virtual size beyond 512-byte cluster L1 limit");
        check(!std::filesystem::exists(oversize.path()), "qcow2 oversize create does not create file");
    }
    {
        TempFile oversize("qcow2-oversize-default", ".qcow2");
        img_instance over_io{};

        check(
            create_image(
                oversize.text(),
                (1ULL << 51) + 512ULL,
                0U,
                IMG_OPEN_FLAG_MUST_CREATE,
                &over_io) == IMG_STATUS_INVALID_ARGUMENT,
            "qcow2 rejects virtual size beyond default cluster L1 limit");
        check(!std::filesystem::exists(oversize.path()), "qcow2 default oversize create does not create file");
    }
}

void test_create_flags_and_protection()
{
    TempFile existing("qcow2-existing", ".qcow2");

    {
        std::ofstream stream(existing.path(), std::ios::binary);

        stream << "keep";
        stream.close();
        check(read_text_file(existing.text()) == "keep", "qcow2 writes preexisting sentinel");
    }
    {
        img_instance io{};

        check(
            create_image(existing.text(), kDiskSize, 0U, IMG_OPEN_FLAG_MUST_CREATE, &io) ==
                IMG_STATUS_ALREADY_EXISTS,
            "qcow2 MUST_CREATE rejects existing file");
        check(read_text_file(existing.text()) == "keep", "qcow2 MUST_CREATE preserves existing file");
    }
    {
        img_instance io{};

        check(
            create_image(existing.text(), kDiskSize, 0U, IMG_OPEN_FLAG_ALLOW_CREATE, &io) ==
                IMG_STATUS_LAYOUT_ERROR,
            "qcow2 ALLOW_CREATE rejects existing invalid layout");
        check(read_text_file(existing.text()) == "keep", "qcow2 ALLOW_CREATE preserves invalid file");
    }
    {
        img_instance io{};

        check(open_default(existing.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_LAYOUT_ERROR,
              "qcow2 OPEN_EXISTING rejects invalid layout");
        check(read_text_file(existing.text()) == "keep", "qcow2 OPEN_EXISTING preserves invalid file");
    }
    {
        TempFile missing("qcow2-missing", ".qcow2");
        img_instance io{};

        check(open_default(missing.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_NOT_FOUND,
              "qcow2 OPEN_EXISTING missing file is not-found");
    }
    {
        TempFile empty("qcow2-empty", ".qcow2");
        img_instance io{};

        {
            std::ofstream stream(empty.path(), std::ios::binary);

            stream.close();
        }
        check(std::filesystem::exists(empty.path()) && file_size_of(empty.text()) == 0U,
              "qcow2 creates empty preexisting file");
        check(
            create_image(empty.text(), kDiskSize, 0U, IMG_OPEN_FLAG_ALLOW_CREATE, &io) == IMG_STATUS_OK,
            "qcow2 ALLOW_CREATE initializes empty file");
        check(io.io.size_bytes == kDiskSize, "qcow2 empty file initialized size");
        img_instance_close(&io);
        check(probe_image(empty.text()) == IMG_STATUS_OK, "qcow2 initialized empty file reopens");
    }
    {
        TempFile existing_valid("qcow2-existing-valid", ".qcow2");
        img_instance io{};

        check(create_base(existing_valid), "qcow2 creates base for ALLOW_CREATE test");
        check(
            create_image(existing_valid.text(), 8ULL * 1024ULL * 1024ULL, 512U, IMG_OPEN_FLAG_ALLOW_CREATE, &io) ==
                IMG_STATUS_OK,
            "qcow2 ALLOW_CREATE opens existing valid image");
        check(io.io.size_bytes == kDiskSize, "qcow2 ALLOW_CREATE ignores create parameters for existing image");
        img_instance_close(&io);
    }
    {
        TempFile bad_sector("qcow2-bad-sector", ".qcow2");
        img_instance io{};

        check(
            open_with_options(
                bad_sector.text().c_str(),
                IMG_OPEN_FLAG_MUST_CREATE,
                4096U,
                kDiskSize,
                nullptr,
                &io) == IMG_STATUS_UNSUPPORTED,
            "qcow2 rejects non-512 sector size");
        check(!std::filesystem::exists(bad_sector.path()), "qcow2 rejected sector size does not create file");
    }
    {
        TempFile existing_ro("qcow2-existing-ro", ".qcow2");
        img_instance io{};

        check(create_base(existing_ro), "qcow2 creates base for sector size existing test");
        check(
            open_with_options(existing_ro.text().c_str(), IMG_OPEN_FLAG_READ_ONLY, 4096U, 0U, nullptr, &io) ==
                IMG_STATUS_UNSUPPORTED,
            "qcow2 rejects non-512 sector size on existing image");
    }
    check_exclusive_create([](const std::string& path, std::uint32_t flags, std::uint64_t size, img_instance* io) {
        return create_image(path, size, 0U, flags, io);
    });
}

void test_feature_and_header_validation()
{
    TempFile base("qcow2-base-features", ".qcow2");
    RawHeader h{};

    check(create_base(base), "qcow2 creates base for header validation");
    check(read_raw_header(base.text(), &h), "qcow2 reads base header");
    const std::uint64_t cluster = h.cluster_size();

    struct RejectCase {
        const char* name;
        std::uint32_t offset;
        std::uint64_t width;
        std::uint64_t value;
        img_status expected;
    };
    const RejectCase reject_cases[] = {
        { "bad magic", 0U, 4U, 0x514649faULL, IMG_STATUS_LAYOUT_ERROR },
        { "version 1", 4U, 4U, 1ULL, IMG_STATUS_UNSUPPORTED },
        { "version 2", 4U, 4U, 2ULL, IMG_STATUS_UNSUPPORTED },
        { "version 4", 4U, 4U, 4ULL, IMG_STATUS_UNSUPPORTED },
        { "cluster bits 8", 20U, 4U, 8ULL, IMG_STATUS_LAYOUT_ERROR },
        { "cluster bits 22", 20U, 4U, 22ULL, IMG_STATUS_LAYOUT_ERROR },
        { "cluster bits 31", 20U, 4U, 31ULL, IMG_STATUS_LAYOUT_ERROR },
        { "crypt method 1", 32U, 4U, 1ULL, IMG_STATUS_UNSUPPORTED },
        { "crypt method 2", 32U, 4U, 2ULL, IMG_STATUS_UNSUPPORTED },
        { "crypt method 3", 32U, 4U, 3ULL, IMG_STATUS_LAYOUT_ERROR },
        { "incompat dirty", 72U, 8U, 1ULL << 0, IMG_STATUS_UNSUPPORTED },
        { "incompat corrupt", 72U, 8U, 1ULL << 1, IMG_STATUS_UNSUPPORTED },
        { "incompat external data", 72U, 8U, 1ULL << 2, IMG_STATUS_UNSUPPORTED },
        { "incompat compression", 72U, 8U, 1ULL << 3, IMG_STATUS_UNSUPPORTED },
        { "incompat extended l2", 72U, 8U, 1ULL << 4, IMG_STATUS_UNSUPPORTED },
        { "incompat unknown", 72U, 8U, 1ULL << 10, IMG_STATUS_UNSUPPORTED },
        { "compat lazy", 80U, 8U, 1ULL << 0, IMG_STATUS_UNSUPPORTED },
        { "compat unknown", 80U, 8U, 1ULL << 10, IMG_STATUS_UNSUPPORTED },
        { "autoclear bitmaps", 88U, 8U, 1ULL << 0, IMG_STATUS_UNSUPPORTED },
        { "autoclear raw extern", 88U, 8U, 1ULL << 1, IMG_STATUS_UNSUPPORTED },
        { "autoclear unknown", 88U, 8U, 1ULL << 10, IMG_STATUS_UNSUPPORTED },
        { "refcount order 0", 96U, 4U, 0ULL, IMG_STATUS_UNSUPPORTED },
        { "refcount order 3", 96U, 4U, 3ULL, IMG_STATUS_UNSUPPORTED },
        { "refcount order 5", 96U, 4U, 5ULL, IMG_STATUS_UNSUPPORTED },
        { "refcount order 7", 96U, 4U, 7ULL, IMG_STATUS_LAYOUT_ERROR },
        { "header length 103", 100U, 4U, 103ULL, IMG_STATUS_LAYOUT_ERROR },
        { "header length 113", 100U, 4U, 113ULL, IMG_STATUS_LAYOUT_ERROR },
        { "header length too large", 100U, 4U, static_cast<std::uint64_t>(cluster + 8U), IMG_STATUS_LAYOUT_ERROR },
        { "compression type 1", 104U, 1U, 1ULL, IMG_STATUS_UNSUPPORTED },
        { "compression type 2", 104U, 1U, 2ULL, IMG_STATUS_LAYOUT_ERROR },
        { "header padding nonzero", 108U, 1U, 1ULL, IMG_STATUS_LAYOUT_ERROR },
        { "backing offset out of cluster", 8U, 8U, cluster, IMG_STATUS_LAYOUT_ERROR },
        { "snapshot count", 60U, 4U, 1ULL, IMG_STATUS_UNSUPPORTED },
        { "snapshot offset without snapshots", 64U, 8U, cluster, IMG_STATUS_LAYOUT_ERROR },
        { "l1 size zero", 36U, 4U, 0ULL, IMG_STATUS_LAYOUT_ERROR },
        { "l1 size over limit", 36U, 4U, (32ULL * 1024ULL * 1024ULL / 8ULL) + 1ULL, IMG_STATUS_LAYOUT_ERROR },
        { "l1 offset unaligned", 40U, 8U, h.l1_offset + 512U, IMG_STATUS_LAYOUT_ERROR },
        { "l1 offset zero", 40U, 8U, 0ULL, IMG_STATUS_LAYOUT_ERROR },
        { "l1 offset beyond file", 40U, 8U, 100ULL * cluster, IMG_STATUS_LAYOUT_ERROR },
        { "refcount clusters zero", 56U, 4U, 0ULL, IMG_STATUS_LAYOUT_ERROR },
        { "refcount clusters over limit", 56U, 4U, 130ULL, IMG_STATUS_LAYOUT_ERROR },
        { "refcount offset unaligned", 48U, 8U, h.rt_offset + 512U, IMG_STATUS_LAYOUT_ERROR },
        { "refcount offset zero", 48U, 8U, 0ULL, IMG_STATUS_LAYOUT_ERROR },
        { "refcount offset beyond file", 48U, 8U, 100ULL * cluster, IMG_STATUS_LAYOUT_ERROR }
    };

    for (const RejectCase& item : reject_cases) {
        TempFile copy("qcow2-header-case", ".qcow2");

        check(copy_file_to(base.text(), copy.path()), "qcow2 copies base for header case");
        if (item.width == 1U) {
            check(patch_u8(copy.text(), item.offset, static_cast<std::uint8_t>(item.value)), "qcow2 patches u8");
        } else if (item.width == 4U) {
            check(patch_u32(copy.text(), item.offset, static_cast<std::uint32_t>(item.value)), "qcow2 patches u32");
        } else {
            check(patch_u64(copy.text(), item.offset, item.value), "qcow2 patches u64");
        }
        check(probe_image(copy.text()) == item.expected,
              std::string("qcow2 header validation: ") + item.name);
    }

    {
        TempFile copy("qcow2-backing", ".qcow2");
        check(copy_file_to(base.text(), copy.path()), "qcow2 copies base for backing");
        check(patch_u64(copy.text(), 8U, 512U) && patch_u32(copy.text(), 16U, 3U), "qcow2 patches backing fields");
        check(probe_image(copy.text()) == IMG_STATUS_UNSUPPORTED, "qcow2 rejects backing reference");
    }
    {
        TempFile copy("qcow2-backing-size", ".qcow2");
        check(copy_file_to(base.text(), copy.path()), "qcow2 copies base for backing size");
        check(patch_u32(copy.text(), 16U, 1U), "qcow2 patches backing size");
        check(probe_image(copy.text()) == IMG_STATUS_LAYOUT_ERROR, "qcow2 rejects backing size without offset");
    }
    {
        TempFile copy("qcow2-size-misaligned", ".qcow2");
        check(copy_file_to(base.text(), copy.path()), "qcow2 copies base for misaligned size");
        check(patch_u64(copy.text(), 24U, kDiskSize - 1U), "qcow2 patches misaligned virtual size");
        check(probe_image(copy.text()) == IMG_STATUS_LAYOUT_ERROR, "qcow2 rejects non-512-aligned virtual size");
    }
    {
        TempFile copy("qcow2-l1-coverage", ".qcow2");
        check(copy_file_to(base.text(), copy.path()), "qcow2 copies base for L1 coverage");
        check(patch_u64(copy.text(), 24U, 1024ULL * 1024ULL * 1024ULL), "qcow2 grows virtual size beyond L1 coverage");
        check(probe_image(copy.text()) == IMG_STATUS_LAYOUT_ERROR, "qcow2 rejects L1 table not covering size");
    }
    {
        TempFile copy("qcow2-header-104", ".qcow2");
        check(copy_file_to(base.text(), copy.path()), "qcow2 copies base for header length 104");
        check(patch_u32(copy.text(), 100U, 104U), "qcow2 patches header length to 104");
        check(probe_image(copy.text()) == IMG_STATUS_OK, "qcow2 accepts 104-byte v3 header");
    }

    {
        TempFile feature_name("qcow2-feature-name", ".qcow2");
        std::uint8_t extension[64];
        const std::uint64_t extension_offset = h.header_length;

        check(copy_file_to(base.text(), feature_name.path()), "qcow2 copies base for feature name table");
        std::memset(extension, 0, sizeof(extension));
        put_be32(extension + 0U, 0x6803f857U);
        put_be32(extension + 4U, 48U);
        extension[8] = 0U;
        extension[9] = 0U;
        std::memcpy(extension + 10U, "dirty bit", 9U);
        check(write_file_at(feature_name.text(), extension_offset, extension, 56U),
              "qcow2 writes feature name table extension");
        check(probe_image(feature_name.text()) == IMG_STATUS_OK,
              "qcow2 accepts v3 feature name table extension");
    }
    {
        TempFile feature_bad("qcow2-feature-name-bad", ".qcow2");

        check(copy_file_to(base.text(), feature_bad.path()), "qcow2 copies base for bad feature table");
        check(patch_u32(feature_bad.text(), h.header_length + 4U, 47U), "qcow2 patches bad feature table length");
        check(probe_image(feature_bad.text()) == IMG_STATUS_LAYOUT_ERROR,
              "qcow2 rejects malformed feature name table length");
    }
    {
        TempFile unknown("qcow2-unknown-extension", ".qcow2");
        std::uint8_t extension[16];

        check(copy_file_to(base.text(), unknown.path()), "qcow2 copies base for unknown extension");
        std::memset(extension, 0, sizeof(extension));
        put_be32(extension + 0U, 0x12345678U);
        put_be32(extension + 4U, 3U);
        std::memcpy(extension + 8U, "abc", 3U);
        check(write_file_at(unknown.text(), h.header_length, extension, sizeof(extension)),
              "qcow2 writes unknown extension");
        check(probe_image(unknown.text()) == IMG_STATUS_OK, "qcow2 skips valid unknown extension");
    }
    {
        TempFile bad_pad("qcow2-unknown-extension-pad", ".qcow2");
        std::uint8_t extension[16];

        check(copy_file_to(base.text(), bad_pad.path()), "qcow2 copies base for nonzero extension padding");
        std::memset(extension, 0x11, sizeof(extension));
        put_be32(extension + 0U, 0x12345678U);
        put_be32(extension + 4U, 3U);
        std::memcpy(extension + 8U, "abc", 3U);
        extension[11] = 1U;
        check(write_file_at(bad_pad.text(), h.header_length, extension, sizeof(extension)),
              "qcow2 writes nonzero padding extension");
        check(probe_image(bad_pad.text()) == IMG_STATUS_LAYOUT_ERROR,
              "qcow2 rejects nonzero extension padding");
    }
    {
        TempFile extent_bad("qcow2-extension-overflow", ".qcow2");

        check(copy_file_to(base.text(), extent_bad.path()), "qcow2 copies base for extension overflow");
        check(patch_u32(extent_bad.text(), h.header_length + 4U, 0x00ffffffU),
              "qcow2 patches extension length overflow");
        check(probe_image(extent_bad.text()) == IMG_STATUS_LAYOUT_ERROR,
              "qcow2 rejects extension length beyond cluster");
    }
    {
        TempFile end_bad("qcow2-end-length", ".qcow2");

        check(copy_file_to(base.text(), end_bad.path()), "qcow2 copies base for END length");
        check(patch_u32(end_bad.text(), h.header_length + 4U, 1U), "qcow2 patches END length");
        check(probe_image(end_bad.text()) == IMG_STATUS_LAYOUT_ERROR, "qcow2 rejects nonzero END length");
    }
    {
        TempFile missing_end("qcow2-missing-end", ".qcow2");
        const std::uint64_t area = cluster - h.header_length;

        check(copy_file_to(base.text(), missing_end.path()), "qcow2 copies base for missing END");
        check(patch_u32(missing_end.text(), h.header_length, 0x12345678U), "qcow2 writes extension type");
        check(patch_u32(missing_end.text(), h.header_length + 4U, static_cast<std::uint32_t>(area - 8U)),
              "qcow2 fills extension area without END");
        check(probe_image(missing_end.text()) == IMG_STATUS_LAYOUT_ERROR,
              "qcow2 rejects extension area without END");
    }
    {
        TempFile bitmaps("qcow2-bitmaps-ext", ".qcow2");
        std::uint8_t extension[32];

        check(copy_file_to(base.text(), bitmaps.path()), "qcow2 copies base for bitmaps extension");
        std::memset(extension, 0, sizeof(extension));
        put_be32(extension + 0U, 0x23852875U);
        put_be32(extension + 4U, 24U);
        put_be32(extension + 8U, 1U);
        put_be32(extension + 12U, 0U);
        put_be64(extension + 16U, 1024U);
        put_be64(extension + 24U, cluster);
        check(write_file_at(bitmaps.text(), h.header_length, extension, sizeof(extension)),
              "qcow2 writes bitmaps extension");
        check(probe_image(bitmaps.text()) == IMG_STATUS_UNSUPPORTED, "qcow2 rejects bitmaps extension");
    }
    {
        TempFile bitmaps_bad("qcow2-bitmaps-ext-bad", ".qcow2");

        check(copy_file_to(base.text(), bitmaps_bad.path()), "qcow2 copies base for malformed bitmaps extension");
        check(patch_u32(bitmaps_bad.text(), h.header_length, 0x23852875U) &&
                  patch_u32(bitmaps_bad.text(), h.header_length + 4U, 23U),
              "qcow2 writes malformed bitmaps extension");
        check(probe_image(bitmaps_bad.text()) == IMG_STATUS_LAYOUT_ERROR,
              "qcow2 rejects malformed bitmaps extension length");
    }
    {
        TempFile crypto("qcow2-crypto-ext", ".qcow2");
        std::uint8_t extension[24];

        check(copy_file_to(base.text(), crypto.path()), "qcow2 copies base for crypto extension");
        std::memset(extension, 0, sizeof(extension));
        put_be32(extension + 0U, 0x0537be77U);
        put_be32(extension + 4U, 16U);
        check(write_file_at(crypto.text(), h.header_length, extension, sizeof(extension)),
              "qcow2 writes crypto extension");
        check(probe_image(crypto.text()) == IMG_STATUS_LAYOUT_ERROR,
              "qcow2 rejects crypto extension without LUKS crypt method");
    }
    {
        TempFile external("qcow2-external-ext", ".qcow2");
        std::uint8_t extension[16];

        check(copy_file_to(base.text(), external.path()), "qcow2 copies base for external data extension");
        std::memset(extension, 0, sizeof(extension));
        put_be32(extension + 0U, 0x44415441U);
        put_be32(extension + 4U, 4U);
        std::memcpy(extension + 8U, "data", 4U);
        check(write_file_at(external.text(), h.header_length, extension, sizeof(extension)),
              "qcow2 writes external data extension");
        check(probe_image(external.text()) == IMG_STATUS_UNSUPPORTED,
              "qcow2 rejects external data file extension");
    }
    {
        TempFile backing_fmt("qcow2-backing-fmt-ext", ".qcow2");
        std::uint8_t extension[16];

        check(copy_file_to(base.text(), backing_fmt.path()), "qcow2 copies base for backing format extension");
        std::memset(extension, 0, sizeof(extension));
        put_be32(extension + 0U, 0xe2792acaU);
        put_be32(extension + 4U, 3U);
        std::memcpy(extension + 8U, "raw", 3U);
        check(write_file_at(backing_fmt.text(), h.header_length, extension, sizeof(extension)),
              "qcow2 writes backing format extension");
        check(probe_image(backing_fmt.text()) == IMG_STATUS_UNSUPPORTED,
              "qcow2 rejects backing format extension");
    }
    {
        TempFile duplicate("qcow2-duplicate-ext", ".qcow2");
        std::uint8_t extension[112];

        check(copy_file_to(base.text(), duplicate.path()), "qcow2 copies base for duplicate extension");
        std::memset(extension, 0, sizeof(extension));
        put_be32(extension + 0U, 0x6803f857U);
        put_be32(extension + 4U, 48U);
        put_be32(extension + 56U, 0x6803f857U);
        put_be32(extension + 60U, 48U);
        check(write_file_at(duplicate.text(), h.header_length, extension, sizeof(extension)),
              "qcow2 writes duplicate extensions");
        check(probe_image(duplicate.text()) == IMG_STATUS_LAYOUT_ERROR,
              "qcow2 rejects duplicate header extensions");
    }

    {
        TempFile truncated("qcow2-truncated", ".qcow2");

        check(copy_file_to(base.text(), truncated.path()), "qcow2 copies base for truncation");
        std::error_code error;
        std::filesystem::resize_file(truncated.path(), 100U, error);
        check(!error, "qcow2 truncates image below header");
        check(probe_image(truncated.text()) == IMG_STATUS_LAYOUT_ERROR,
              "qcow2 rejects truncated image smaller than cluster");
    }
    {
        TempFile truncated_tail("qcow2-truncated-l1-tail", ".qcow2");

        check(copy_file_to(base.text(), truncated_tail.path()), "qcow2 copies base for L1 tail truncation");
        std::error_code error;
        std::filesystem::resize_file(truncated_tail.path(), h.l1_offset + 8U, error);
        check(!error && probe_image(truncated_tail.text()) == IMG_STATUS_OK,
              "qcow2 accepts partial final L1 cluster file size");
        std::filesystem::resize_file(truncated_tail.path(), h.l1_offset + 4U, error);
        check(!error && probe_image(truncated_tail.text()) == IMG_STATUS_LAYOUT_ERROR,
              "qcow2 rejects file shorter than required L1 bytes");
    }
    {
        TempFile appended("qcow2-appended-tail", ".qcow2");

        check(copy_file_to(base.text(), appended.path()), "qcow2 copies base for non-multiple tail");
        std::uint8_t extra[123];

        std::memset(extra, 0, sizeof(extra));
        {
            std::FILE* stream = std::fopen(appended.text().c_str(), "ab");
            bool ok = stream != nullptr;

            if (ok) {
                ok = std::fwrite(extra, 1U, sizeof(extra), stream) == sizeof(extra);
                std::fclose(stream);
            }
            check(ok, "qcow2 appends non-cluster-multiple tail");
        }
        check(probe_image(appended.text()) == IMG_STATUS_OK,
              "qcow2 accepts non-cluster-multiple file size tail");
    }
}

void test_l1_l2_and_refcount_validation()
{
    TempFile base("qcow2-base-l2", ".qcow2");
    img_instance io{};
    RawHeader h{};
    std::uint8_t pattern[kDefaultCluster];

    std::memset(pattern, 0xA5, sizeof(pattern));
    check(create_base(base), "qcow2 creates base for L1/L2 validation");
    check(
        open_default(base.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK,
        "qcow2 opens base for L1/L2 write");
    check(byteio_write_at(&io.io, 0U, pattern, sizeof(pattern)) == BYTEIO_STATUS_OK,
          "qcow2 writes first cluster for validation base");
    img_instance_close(&io);
    check(read_raw_header(base.text(), &h), "qcow2 reads base header with data");
    check(probe_image(base.text()) == IMG_STATUS_OK, "qcow2 written image passes validation");

    std::uint64_t l1_raw = 0U;
    check(get_l1(base.text(), h, 0U, &l1_raw), "qcow2 reads L1 entry");
    const std::uint64_t l2_offset = l1_raw & 0x00fffffffffffe00ULL;
    std::uint64_t l2_raw = 0U;
    check(get_l2(base.text(), l2_offset, 0U, &l2_raw), "qcow2 reads L2 entry");
    const std::uint64_t data_offset = l2_raw & 0x00fffffffffffe00ULL;
    const std::uint64_t l2_cluster = l2_offset / h.cluster_size();
    const std::uint64_t data_cluster = data_offset / h.cluster_size();
    std::uint16_t refcount = 0U;

    check(get_refcount(base.text(), h, l2_cluster, &refcount) && refcount == 1U,
          "qcow2 L2 table refcount is 1");
    check(get_refcount(base.text(), h, data_cluster, &refcount) && refcount == 1U,
          "qcow2 data cluster refcount is 1");

    struct PatchCase {
        const char* name;
        int target;
        std::uint64_t value;
        img_status expected;
    };
    const PatchCase cases[] = {
        { "L1 reserved bit", 0, 1ULL, IMG_STATUS_LAYOUT_ERROR },
        { "L1 unaligned offset", 0, l1_raw + 512U, IMG_STATUS_LAYOUT_ERROR },
        { "L1 offset beyond file", 0, 100ULL * h.cluster_size(), IMG_STATUS_LAYOUT_ERROR },
        { "L1 offset overlaps header", 0, 0ULL | (1ULL << 63), IMG_STATUS_LAYOUT_ERROR },
        { "L1 offset overlaps refcount table", 0, h.rt_offset | (1ULL << 63), IMG_STATUS_LAYOUT_ERROR },
        { "L1 offset overlaps L1 table", 0, h.l1_offset | (1ULL << 63), IMG_STATUS_LAYOUT_ERROR },
        { "L2 reserved bit", 1, l2_raw | 2ULL, IMG_STATUS_LAYOUT_ERROR },
        { "L2 zero plain orphans data", 1, 1ULL, IMG_STATUS_LAYOUT_ERROR },
        { "L2 zero plain with copied", 1, 1ULL | (1ULL << 63), IMG_STATUS_LAYOUT_ERROR },
        { "L2 zero allocated valid", 1, data_offset | 1ULL | (1ULL << 63), IMG_STATUS_OK },
        { "L2 zero allocated uncopied", 1, data_offset | 1ULL, IMG_STATUS_OK },
        { "L2 zero allocated unaligned", 1, (data_offset + 512U) | 1ULL | (1ULL << 63), IMG_STATUS_LAYOUT_ERROR },
        { "L2 zero allocated beyond file", 1, (100ULL * h.cluster_size()) | 1ULL | (1ULL << 63), IMG_STATUS_LAYOUT_ERROR },
        { "L2 zero allocated overlaps L1", 1, h.l1_offset | 1ULL | (1ULL << 63), IMG_STATUS_LAYOUT_ERROR },
        { "L2 zero reserved bit", 1, 1ULL | 2ULL, IMG_STATUS_LAYOUT_ERROR },
        { "L2 compressed", 1, (data_offset & ~(1ULL << 63)) | (1ULL << 62), IMG_STATUS_UNSUPPORTED },
        { "L2 compressed with copied", 1, data_offset | (1ULL << 62) | (1ULL << 63), IMG_STATUS_LAYOUT_ERROR },
        { "L2 copied without offset", 1, 1ULL << 63, IMG_STATUS_LAYOUT_ERROR },
        { "L2 unaligned offset", 1, (data_offset + 512U) | (1ULL << 63), IMG_STATUS_LAYOUT_ERROR },
        { "L2 offset beyond file", 1, (100ULL * h.cluster_size()) | (1ULL << 63), IMG_STATUS_LAYOUT_ERROR },
        { "L2 data overlaps L1", 1, h.l1_offset | (1ULL << 63), IMG_STATUS_LAYOUT_ERROR },
        { "L2 data overlaps refcount block", 1, (2ULL * h.cluster_size()) | (1ULL << 63), IMG_STATUS_LAYOUT_ERROR },
        { "L2 data overlaps L2 table", 1, l2_offset | (1ULL << 63), IMG_STATUS_LAYOUT_ERROR }
    };

    for (const PatchCase& item : cases) {
        TempFile copy("qcow2-l1l2-case", ".qcow2");

        check(copy_file_to(base.text(), copy.path()), "qcow2 copies base for L1/L2 case");
        if (item.target == 0) {
            check(set_l1(copy.text(), h, 0U, item.value), "qcow2 patches L1 entry");
        } else {
            check(set_l2(copy.text(), l2_offset, 0U, item.value), "qcow2 patches L2 entry");
        }
        check(probe_image(copy.text()) == item.expected, std::string("qcow2 L1/L2 validation: ") + item.name);
    }

    {
        TempFile shared("qcow2-shared-data", ".qcow2");

        check(copy_file_to(base.text(), shared.path()), "qcow2 copies base for shared data refcount");
        check(set_l2(shared.text(), l2_offset, 1U, data_offset), "qcow2 points second L2 entry to shared data");
        check(probe_image(shared.text()) == IMG_STATUS_LAYOUT_ERROR,
              "qcow2 rejects shared data with refcount 1");
        check(set_refcount(shared.text(), h, data_cluster, 2U), "qcow2 raises shared data refcount to 2");
        check(probe_image(shared.text()) == IMG_STATUS_OK,
              "qcow2 accepts shared data with refcount 2");
    }

    {
        TempFile bad_table("qcow2-refcount-table", ".qcow2");
        std::uint64_t entry = 0U;

        check(copy_file_to(base.text(), bad_table.path()), "qcow2 copies base for refcount table case");
        check(read_u64_at(bad_table.text(), h.rt_offset, &entry), "qcow2 reads refcount table entry");
        check(patch_u64(bad_table.text(), h.rt_offset, entry | 1ULL), "qcow2 patches refcount table reserved bit");
        check(probe_image(bad_table.text()) == IMG_STATUS_LAYOUT_ERROR,
              "qcow2 rejects refcount table reserved bit");
        check(patch_u64(bad_table.text(), h.rt_offset, entry + 512U),
              "qcow2 patches refcount table unaligned offset");
        check(probe_image(bad_table.text()) == IMG_STATUS_LAYOUT_ERROR,
              "qcow2 rejects refcount table unaligned block offset");
        check(patch_u64(bad_table.text(), h.rt_offset, h.l1_offset),
              "qcow2 patches refcount table to overlap L1");
        check(probe_image(bad_table.text()) == IMG_STATUS_LAYOUT_ERROR,
              "qcow2 rejects refcount block overlapping L1");
        check(patch_u64(bad_table.text(), h.rt_offset, 100ULL * h.cluster_size()),
              "qcow2 patches refcount table beyond file");
        check(probe_image(bad_table.text()) == IMG_STATUS_LAYOUT_ERROR,
              "qcow2 rejects refcount block beyond file");
    }

    {
        TempFile rc_zero("qcow2-refcount-zero", ".qcow2");
        TempFile rc_two("qcow2-refcount-two", ".qcow2");
        TempFile rc_leak("qcow2-refcount-leak", ".qcow2");

        check(copy_file_to(base.text(), rc_zero.path()), "qcow2 copies base for zero refcount");
        check(set_refcount(rc_zero.text(), h, 0U, 0U), "qcow2 clears header refcount");
        check(probe_image(rc_zero.text()) == IMG_STATUS_LAYOUT_ERROR,
              "qcow2 rejects used header cluster with refcount 0");

        check(copy_file_to(base.text(), rc_two.path()), "qcow2 copies base for over-count");
        check(set_refcount(rc_two.text(), h, data_cluster, 2U), "qcow2 over-counts data cluster");
        check(probe_image(rc_two.text()) == IMG_STATUS_LAYOUT_ERROR,
              "qcow2 rejects refcount higher than references");

        check(copy_file_to(base.text(), rc_leak.path()), "qcow2 copies base for leak");
        check(set_refcount(rc_leak.text(), h, 20U, 1U), "qcow2 marks free cluster referenced");
        check(probe_image(rc_leak.text()) == IMG_STATUS_LAYOUT_ERROR,
              "qcow2 rejects leaked cluster refcount");
    }
    {
        TempFile rc_l2_zero("qcow2-refcount-l2-zero", ".qcow2");

        check(copy_file_to(base.text(), rc_l2_zero.path()), "qcow2 copies base for L2 refcount zero");
        check(set_refcount(rc_l2_zero.text(), h, l2_cluster, 0U), "qcow2 clears L2 refcount");
        check(probe_image(rc_l2_zero.text()) == IMG_STATUS_LAYOUT_ERROR,
              "qcow2 rejects L2 table with refcount 0");
    }
}

void test_data_plane_basic()
{
    TempFile file("qcow2-data", ".qcow2");
    img_instance io{};
    std::uint8_t readback[4096];
    std::uint8_t pattern[4096];

    std::memset(pattern, 0x5A, sizeof(pattern));
    check(create_base(file), "qcow2 creates data plane image");
    check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK,
          "qcow2 opens data plane image");
    check(io.io.size_bytes == kDiskSize, "qcow2 data plane size");
    std::memset(readback, 0xCC, sizeof(readback));
    check(byteio_read_at(&io.io, 0U, readback, sizeof(readback)) == BYTEIO_STATUS_OK,
          "qcow2 reads unallocated cluster");
    check(std::all_of(readback, readback + sizeof(readback), [](std::uint8_t v) { return v == 0U; }),
          "qcow2 unallocated cluster reads zero");
    check(byteio_read_at(&io.io, kDiskSize - sizeof(readback), readback, sizeof(readback)) == BYTEIO_STATUS_OK,
          "qcow2 reads unallocated tail");
    check(std::all_of(readback, readback + sizeof(readback), [](std::uint8_t v) { return v == 0U; }),
          "qcow2 unallocated tail reads zero");
    check(byteio_write_at(&io.io, 0U, pattern, sizeof(pattern)) == BYTEIO_STATUS_OK,
          "qcow2 writes allocated cluster");
    check(byteio_read_at(&io.io, 0U, readback, sizeof(readback)) == BYTEIO_STATUS_OK &&
              std::memcmp(readback, pattern, sizeof(pattern)) == 0,
          "qcow2 reads back written cluster");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "qcow2 flush after write");
    img_instance_close(&io);

    check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 written data image reopens cleanly");
    check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK,
          "qcow2 reopens data image");
    std::memset(readback, 0, sizeof(readback));
    check(byteio_read_at(&io.io, 0U, readback, sizeof(readback)) == BYTEIO_STATUS_OK &&
              std::memcmp(readback, pattern, sizeof(pattern)) == 0,
          "qcow2 persisted data reads back");

    /* Partial write preserves the rest of the cluster. */
    {
        std::uint8_t full[kDefaultCluster];
        std::uint8_t partial[100];
        std::uint8_t check_buf[kDefaultCluster];

        std::memset(full, 0xA5, sizeof(full));
        std::memset(partial, 0xB0, sizeof(partial));
        check(byteio_write_at(&io.io, kDefaultCluster, full, sizeof(full)) == BYTEIO_STATUS_OK,
              "qcow2 writes full cluster");
        check(byteio_write_at(&io.io, kDefaultCluster + 1000U, partial, sizeof(partial)) == BYTEIO_STATUS_OK,
              "qcow2 partial write inside cluster");
        check(byteio_read_at(&io.io, kDefaultCluster, check_buf, sizeof(check_buf)) == BYTEIO_STATUS_OK,
              "qcow2 reads cluster after partial write");
        check(std::all_of(check_buf, check_buf + 1000U, [](std::uint8_t v) { return v == 0xA5U; }) &&
                  std::all_of(check_buf + 1000U, check_buf + 1100U, [](std::uint8_t v) { return v == 0xB0U; }) &&
                  std::all_of(check_buf + 1100U, check_buf + sizeof(check_buf),
                              [](std::uint8_t v) { return v == 0xA5U; }),
              "qcow2 partial write preserves surrounding cluster data");
    }

    /* Cross-cluster write. */
    {
        std::uint8_t cross[300];
        std::uint8_t before[200];
        std::uint8_t after[200];

        std::memset(cross, 0x3C, sizeof(cross));
        check(byteio_write_at(&io.io, 2U * kDefaultCluster - 100U, cross, sizeof(cross)) == BYTEIO_STATUS_OK,
              "qcow2 writes across cluster boundary");
        check(byteio_read_at(&io.io, 2U * kDefaultCluster - 100U, before, sizeof(before)) == BYTEIO_STATUS_OK &&
                  std::all_of(before, before + sizeof(before), [](std::uint8_t v) { return v == 0x3CU; }),
              "qcow2 cross-cluster write first half");
        check(byteio_read_at(&io.io, 2U * kDefaultCluster, after, sizeof(after)) == BYTEIO_STATUS_OK &&
                  std::all_of(after, after + sizeof(after), [](std::uint8_t v) { return v == 0x3CU; }),
              "qcow2 cross-cluster write second half");
        {
            std::uint8_t beyond[100];

            check(byteio_read_at(&io.io, 2U * kDefaultCluster + 200U, beyond, sizeof(beyond)) == BYTEIO_STATUS_OK &&
                      std::all_of(beyond, beyond + sizeof(beyond), [](std::uint8_t v) { return v == 0U; }),
                  "qcow2 cross-cluster write leaves following bytes zero");
        }
    }

    /* Write at the tail of the disk. */
    {
        std::uint8_t tail[300];
        std::uint8_t tail_read[300];

        std::memset(tail, 0x77, sizeof(tail));
        check(byteio_write_at(&io.io, kDiskSize - sizeof(tail), tail, sizeof(tail)) == BYTEIO_STATUS_OK,
              "qcow2 writes near disk tail");
        check(byteio_read_at(&io.io, kDiskSize - sizeof(tail), tail_read, sizeof(tail_read)) == BYTEIO_STATUS_OK &&
                  std::memcmp(tail, tail_read, sizeof(tail)) == 0,
              "qcow2 reads near disk tail");
    }

    /* fill_range across clusters. */
    {
        std::uint8_t filled[2048];

        check(byteio_fill_range(&io.io, 1000U, 200000U, 0xD3U) == BYTEIO_STATUS_OK,
              "qcow2 fill_range across clusters");
        check(byteio_read_at(&io.io, 1000U, filled, sizeof(filled)) == BYTEIO_STATUS_OK &&
                  std::all_of(filled, filled + sizeof(filled), [](std::uint8_t v) { return v == 0xD3U; }),
              "qcow2 fill_range start bytes");
        check(byteio_read_at(&io.io, 1000U + 200000U - sizeof(filled), filled, sizeof(filled)) == BYTEIO_STATUS_OK &&
                  std::all_of(filled, filled + sizeof(filled), [](std::uint8_t v) { return v == 0xD3U; }),
              "qcow2 fill_range end bytes");
        check(byteio_fill_range(&io.io, 1000U, 1000U, 0U) == BYTEIO_STATUS_OK,
              "qcow2 fill_range zero");
        check(byteio_read_at(&io.io, 1000U, filled, sizeof(filled)) == BYTEIO_STATUS_OK &&
                  std::all_of(filled, filled + 1000U, [](std::uint8_t v) { return v == 0U; }) &&
                  std::all_of(filled + 1000U, filled + sizeof(filled),
                              [](std::uint8_t v) { return v == 0xD3U; }),
              "qcow2 fill_range zero reads back with surrounding data intact");
    }

    /* Range validation and zero-length semantics. */
    {
        std::uint8_t byte = 0U;

        check(byteio_read_at(&io.io, kDiskSize, &byte, 0U) == BYTEIO_STATUS_OK, "qcow2 zero-length read at end is ok");
        check(byteio_write_at(&io.io, kDiskSize, &byte, 0U) == BYTEIO_STATUS_OK, "qcow2 zero-length write at end is ok");
        check(byteio_read_at(&io.io, kDiskSize + 1U, &byte, 1U) == BYTEIO_STATUS_OUT_OF_RANGE,
              "qcow2 read past end is invalid");
        check(byteio_write_at(&io.io, kDiskSize - 1U, &byte, 2U) == BYTEIO_STATUS_OUT_OF_RANGE,
              "qcow2 write past end is invalid");
        check(byteio_fill_range(&io.io, kDiskSize, 1U, 0U) == BYTEIO_STATUS_OUT_OF_RANGE,
              "qcow2 fill_range past end is invalid");
        check(byteio_read_at(&io.io, kDiskSize + 1U, &byte, 1U) == BYTEIO_STATUS_OUT_OF_RANGE,
              "qcow2 direct read callback validates range");
    }

    check(img_instance_resize(&io, kDiskSize + 1U) == IMG_STATUS_INVALID_ARGUMENT,
          "qcow2 resize rejects non-512-aligned size");
    check(io.io.size_bytes == kDiskSize, "qcow2 resize failure keeps size");
    check(img_instance_resize(&io, kDiskSize) == IMG_STATUS_OK,
          "qcow2 resize to current size succeeds");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "qcow2 flush before reopen");
    img_instance_close(&io);

    check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 filled image reopens cleanly");

    /* Read-only behavior. */
    check(open_default(file.text(), IMG_OPEN_FLAG_READ_ONLY, &io) == IMG_STATUS_OK,
          "qcow2 opens read-only");
    {
        std::uint8_t ro_buf[16];
        std::uint8_t ro_write[16];

        std::memset(ro_write, 0x99, sizeof(ro_write));
        check(byteio_read_at(&io.io, 0U, ro_buf, sizeof(ro_buf)) == BYTEIO_STATUS_OK, "qcow2 read-only read works");
        check(byteio_write_at(&io.io, 0U, ro_write, sizeof(ro_write)) == BYTEIO_STATUS_READ_ONLY,
              "qcow2 read-only rejects write");
        check(byteio_fill_range(&io.io, 0U, 16U, 0x11U) == BYTEIO_STATUS_READ_ONLY,
              "qcow2 read-only rejects fill_range");
        check(img_instance_resize(&io, kDiskSize) == IMG_STATUS_UNSUPPORTED,
              "qcow2 read-only rejects resize");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "qcow2 read-only flush succeeds");
        img_instance_close(&io);
    }
    check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 read-only operations leave image valid");
}

void test_data_plane_cow()
{
    /* Shared data cluster COW. */
    {
        TempFile file("qcow2-cow-data", ".qcow2");
        img_instance io{};
        RawHeader h{};
        std::uint8_t cluster_a[kDefaultCluster];
        std::uint8_t cluster_b[kDefaultCluster];
        std::uint8_t readback[kDefaultCluster];

        std::memset(cluster_a, 0xAA, sizeof(cluster_a));
        std::memset(cluster_b, 0xBB, sizeof(cluster_b));
        check(create_base(file), "qcow2 creates base for data COW");
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK,
              "qcow2 opens base for data COW");
        check(byteio_write_at(&io.io, 0U, cluster_a, sizeof(cluster_a)) == BYTEIO_STATUS_OK &&
                  byteio_write_at(&io.io, kDefaultCluster, cluster_b, sizeof(cluster_b)) == BYTEIO_STATUS_OK,
              "qcow2 writes two clusters for data COW");
        img_instance_close(&io);
        check(read_raw_header(file.text(), &h), "qcow2 reads header for data COW");

        std::uint64_t l1_raw = 0U;
        std::uint64_t entry0 = 0U;
        std::uint64_t entry1 = 0U;
        check(get_l1(file.text(), h, 0U, &l1_raw), "qcow2 data COW reads L1");
        const std::uint64_t l2_offset = l1_raw & 0x00fffffffffffe00ULL;
        check(get_l2(file.text(), l2_offset, 0U, &entry0) && get_l2(file.text(), l2_offset, 1U, &entry1),
              "qcow2 data COW reads L2 entries");
        const std::uint64_t data0_offset = entry0 & 0x00fffffffffffe00ULL;
        const std::uint64_t data1_offset = entry1 & 0x00fffffffffffe00ULL;
        const std::uint64_t data0_cluster = data0_offset / h.cluster_size();
        const std::uint64_t data1_cluster = data1_offset / h.cluster_size();
        check(data0_cluster != data1_cluster, "qcow2 data COW has two distinct data clusters");
        const std::uint64_t shared_entry = data0_offset;
        check(set_l2(file.text(), l2_offset, 0U, shared_entry) &&
                  set_l2(file.text(), l2_offset, 1U, shared_entry),
              "qcow2 data COW patches L2 entries to share data");
        check(set_refcount(file.text(), h, data0_cluster, 2U) &&
                  set_refcount(file.text(), h, data1_cluster, 0U),
              "qcow2 data COW patches refcounts for shared data");
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 shared data image opens cleanly");

        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK,
              "qcow2 opens shared data image");
        std::memset(readback, 0, sizeof(readback));
        check(byteio_read_at(&io.io, kDefaultCluster, readback, sizeof(readback)) == BYTEIO_STATUS_OK &&
                  std::all_of(readback, readback + sizeof(readback), [](std::uint8_t v) { return v == 0xAAU; }),
              "qcow2 shared data cluster reads shared content");
        {
            std::uint8_t overlay[4] = { 1U, 2U, 3U, 4U };

            check(byteio_write_at(&io.io, kDefaultCluster + 100U, overlay, sizeof(overlay)) == BYTEIO_STATUS_OK,
                  "qcow2 writes shared data cluster triggering COW");
        }
        check(byteio_read_at(&io.io, 0U, readback, sizeof(readback)) == BYTEIO_STATUS_OK &&
                  std::all_of(readback, readback + sizeof(readback), [](std::uint8_t v) { return v == 0xAAU; }),
              "qcow2 COW preserves original shared cluster");
        check(byteio_read_at(&io.io, kDefaultCluster, readback, sizeof(readback)) == BYTEIO_STATUS_OK &&
                  readback[99] == 0xAAU && readback[100] == 1U && readback[104] == 0xAAU,
              "qcow2 COW copies old data and applies partial write");
        img_instance_close(&io);

        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 data COW image reopens cleanly");
        std::uint16_t ref0 = 0U;
        std::uint16_t ref1 = 0U;
        check(get_refcount(file.text(), h, data0_cluster, &ref0) && ref0 == 1U,
              "qcow2 COW old data refcount decremented to 1");
        check(get_l2(file.text(), l2_offset, 1U, &entry1), "qcow2 COW reads new L2 entry");
        const std::uint64_t new_data_cluster = (entry1 & 0x00fffffffffffe00ULL) / h.cluster_size();
        check(new_data_cluster != data0_cluster &&
                  get_refcount(file.text(), h, new_data_cluster, &ref1) && ref1 == 1U,
              "qcow2 COW allocates new data cluster with refcount 1");
    }

    /* Shared L2 table COW. */
    {
        TempFile file("qcow2-cow-l2", ".qcow2");
        img_instance io{};
        RawHeader h{};
        const std::uint64_t small_cluster = 512U;
        const std::uint64_t size = 128ULL * 1024ULL;
        std::uint8_t first[512];

        std::memset(first, 0xDD, sizeof(first));
        check(
            create_image(file.text(), size, 512U, IMG_OPEN_FLAG_MUST_CREATE, &io) == IMG_STATUS_OK,
            "qcow2 creates small-cluster image for L2 COW");
        check(byteio_write_at(&io.io, 0U, first, sizeof(first)) == BYTEIO_STATUS_OK,
              "qcow2 writes first small cluster");
        img_instance_close(&io);
        check(read_raw_header(file.text(), &h), "qcow2 reads small-cluster header");
        check(h.cluster_size() == small_cluster && h.l1_size == 4U, "qcow2 small-cluster geometry");

        std::uint64_t l1_entry0 = 0U;
        std::uint64_t l1_entry1 = 0U;
        check(get_l1(file.text(), h, 0U, &l1_entry0) && get_l1(file.text(), h, 1U, &l1_entry1),
              "qcow2 L2 COW reads L1 entries");
        check(l1_entry1 == 0U, "qcow2 L2 COW second L1 entry empty");
        const std::uint64_t old_l2_offset = l1_entry0 & 0x00fffffffffffe00ULL;
        const std::uint64_t old_l2_cluster = old_l2_offset / small_cluster;
        check(set_l1(file.text(), h, 1U, l1_entry0), "qcow2 L2 COW shares L2 table through second L1 entry");
        check(set_refcount(file.text(), h, old_l2_cluster, 2U),
              "qcow2 L2 COW raises L2 refcount to 2");
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 shared L2 image opens cleanly");

        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK,
              "qcow2 opens shared L2 image");
        {
            std::uint8_t second_region[512];
            std::uint8_t overlay[4] = { 9U, 8U, 7U, 6U };

            std::memset(second_region, 0, sizeof(second_region));
            check(byteio_read_at(&io.io, h.l2_entries() * small_cluster, second_region, sizeof(second_region)) == BYTEIO_STATUS_OK &&
                      std::all_of(second_region, second_region + sizeof(second_region),
                                  [](std::uint8_t v) { return v == 0xDDU; }),
                  "qcow2 shared L2 maps second region to same data");
            check(byteio_write_at(&io.io, h.l2_entries() * small_cluster + 10U, overlay, sizeof(overlay)) == BYTEIO_STATUS_OK,
                  "qcow2 writes shared L2 region triggering L2 and data COW");
        }
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 shared L2 COW image reopens cleanly");

        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK,
              "qcow2 reopens shared L2 COW image");
        {
            std::uint8_t first_read[16];
            std::uint8_t second_read[16];
            const std::uint64_t second_offset = h.l2_entries() * small_cluster;

            check(byteio_read_at(&io.io, 0U, first_read, sizeof(first_read)) == BYTEIO_STATUS_OK &&
                      std::all_of(first_read, first_read + sizeof(first_read),
                                  [](std::uint8_t v) { return v == 0xDDU; }),
                  "qcow2 L2 COW leaves first mapping unchanged");
            check(byteio_read_at(&io.io, second_offset, second_read, sizeof(second_read)) == BYTEIO_STATUS_OK &&
                      second_read[9] == 0xDDU && second_read[10] == 9U && second_read[14] == 0xDDU,
                  "qcow2 L2 COW copies L2 table and applies new data");
        }
        img_instance_close(&io);
    }
}

void test_large_allocation_and_table_growth()
{
    {
        TempFile file("qcow2-multi-block", ".qcow2");
        img_instance io{};

        check(
            create_image(file.text(), 2ULL * 1024ULL * 1024ULL, 512U, IMG_OPEN_FLAG_MUST_CREATE, &io) ==
                IMG_STATUS_OK,
            "qcow2 creates 512-byte cluster image for multi-block writes");
        check(byteio_fill_range(&io.io, 0U, 1024ULL * 1024ULL, 0x6B) == BYTEIO_STATUS_OK,
              "qcow2 fills 1 MiB with 512-byte clusters");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "qcow2 flushes multi-block image");
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 multi-refcount-block image reopens cleanly");
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK,
              "qcow2 reopens multi-block image");
        {
            std::uint8_t sample[1024];

            check(byteio_read_at(&io.io, 1024ULL * 1024ULL - 1024ULL, sample, sizeof(sample)) == BYTEIO_STATUS_OK &&
                      std::all_of(sample, sample + sizeof(sample), [](std::uint8_t v) { return v == 0x6BU; }),
                  "qcow2 multi-block data reads back");
        }
        img_instance_close(&io);
    }
    {
        TempFile file("qcow2-grow-table", ".qcow2");
        img_instance io{};

        check(
            create_image(file.text(), 16ULL * 1024ULL * 1024ULL, 512U, IMG_OPEN_FLAG_MUST_CREATE, &io) ==
                IMG_STATUS_OK,
            "qcow2 creates 16 MiB small-cluster image for table growth");
        check(byteio_fill_range(&io.io, 0U, 9ULL * 1024ULL * 1024ULL, 0x4E) == BYTEIO_STATUS_OK,
              "qcow2 fills 9 MiB with 512-byte clusters to grow refcount table");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "qcow2 flushes grown-table image");
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 grown refcount table image reopens cleanly");
    }
}

void test_zero_cluster_semantics()
{
    const std::uint64_t cluster = 4096U;
    const std::uint64_t disk_size = 8U * cluster;

    /* Full/partial zero writes and zero-plain read semantics. */
    {
        TempFile file("qcow2-zero-write", ".qcow2");
        img_instance io{};
        RawHeader h{};
        L2Slot slot0{};
        L2Slot slot1{};
        std::vector<std::uint8_t> pattern(static_cast<std::size_t>(cluster), 0xA5U);
        std::vector<std::uint8_t> zeros(static_cast<std::size_t>(cluster), 0U);
        std::vector<std::uint8_t> readback(static_cast<std::size_t>(cluster), 0U);

        check(
            create_image(file.text(), disk_size, static_cast<std::uint32_t>(cluster),
                         IMG_OPEN_FLAG_MUST_CREATE, &io) == IMG_STATUS_OK,
            "qcow2 creates image for zero cluster semantics");
        check(byteio_write_at(&io.io, 0U, pattern.data(), pattern.size()) == BYTEIO_STATUS_OK &&
                  byteio_write_at(&io.io, cluster, pattern.data(), pattern.size()) == BYTEIO_STATUS_OK,
              "qcow2 writes two nonzero clusters");
        img_instance_close(&io);

        check(read_raw_header(file.text(), &h), "qcow2 reads zero semantics header");
        check(read_l2_slot(file.text(), h, 0U, &slot0) && read_l2_slot(file.text(), h, 1U, &slot1),
              "qcow2 reads zero semantics L2 slots");
        check(slot0.l2_raw != 0U && slot1.l2_raw != 0U, "qcow2 zero semantics slots are allocated");
        const std::uint64_t data0 = slot0.l2_raw & kL2OffsetMask;
        const std::uint64_t data1 = slot1.l2_raw & kL2OffsetMask;
        std::uint16_t refcount = 0U;

        check(get_refcount(file.text(), h, data0 / cluster, &refcount) && refcount == 1U &&
                  get_refcount(file.text(), h, data1 / cluster, &refcount) && refcount == 1U,
              "qcow2 zero semantics initial data refcounts are 1");

        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK,
              "qcow2 reopens for full zero write");
        check(byteio_write_at(&io.io, 0U, zeros.data(), zeros.size()) == BYTEIO_STATUS_OK,
              "qcow2 writes full zero cluster over data");
        img_instance_close(&io);

        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 zero write image validates");
        check(read_l2_slot(file.text(), h, 0U, &slot0) && slot0.l2_raw == 1U,
              "qcow2 full zero write becomes zero-plain descriptor");
        check(read_l2_slot(file.text(), h, 1U, &slot1) && slot1.l2_raw != 0U &&
                  (slot1.l2_raw & 1U) == 0U,
              "qcow2 full zero write leaves other cluster normal");
        check(get_refcount(file.text(), h, data0 / cluster, &refcount) && refcount == 0U,
              "qcow2 full zero write releases old data cluster refcount");
        check(get_refcount(file.text(), h, data1 / cluster, &refcount) && refcount == 1U,
              "qcow2 full zero write keeps other data refcount");

        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK,
              "qcow2 reopens after full zero write");
        check(byteio_read_at(&io.io, 0U, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0U; }),
              "qcow2 zero-plain cluster reads zero");
        check(byteio_read_at(&io.io, cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0xA5U; }),
              "qcow2 other cluster still reads data");

        /* Partial zero write on zero-plain must not allocate a data cluster. */
        check(byteio_write_at(&io.io, 64U, zeros.data(), 128U) == BYTEIO_STATUS_OK,
              "qcow2 partial zero write on zero-plain");
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 partial zero on zero-plain validates");
        check(read_l2_slot(file.text(), h, 0U, &slot0) && slot0.l2_raw == 1U,
              "qcow2 partial zero keeps zero-plain descriptor");

        /* Partial nonzero write on zero-plain allocates a fresh data cluster. */
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK,
              "qcow2 reopens for partial write on zero-plain");
        {
            const std::uint8_t bytes[4] = { 1U, 2U, 3U, 4U };

            check(byteio_write_at(&io.io, 100U, bytes, sizeof(bytes)) == BYTEIO_STATUS_OK,
                  "qcow2 partial nonzero write on zero-plain");
        }
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 zero-plain partial write validates");
        check(read_l2_slot(file.text(), h, 0U, &slot0) && slot0.l2_raw != 0U &&
                  (slot0.l2_raw & 1U) == 0U,
              "qcow2 partial nonzero write makes normal descriptor");
        const std::uint64_t new_data = slot0.l2_raw & kL2OffsetMask;
        check((slot0.l2_raw & (1ULL << 63)) != 0U,
              "qcow2 partial nonzero write uses copied normal descriptor");
        check(get_refcount(file.text(), h, new_data / cluster, &refcount) && refcount == 1U,
              "qcow2 zero-plain partial write new data refcount is 1");
        if (new_data != data0) {
            check(get_refcount(file.text(), h, data0 / cluster, &refcount) && refcount == 0U,
                  "qcow2 zero-plain partial write releases old data cluster");
        }
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK,
              "qcow2 reopens after partial write on zero-plain");
        check(byteio_read_at(&io.io, 0U, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.begin() + 100, [](std::uint8_t v) { return v == 0U; }) &&
                  readback[100] == 1U && readback[103] == 4U &&
                  std::all_of(readback.begin() + 104, readback.end(),
                              [](std::uint8_t v) { return v == 0U; }),
              "qcow2 partial write on zero-plain preserves zero surroundings");
        img_instance_close(&io);

        /* fill_range full zero uses zero cluster semantics too. */
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK,
              "qcow2 reopens for fill_range zero");
        check(byteio_fill_range(&io.io, cluster, cluster, 0U) == BYTEIO_STATUS_OK,
              "qcow2 fill_range full cluster zero");
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 fill_range zero validates");
        check(read_l2_slot(file.text(), h, 1U, &slot1) && slot1.l2_raw == 1U,
              "qcow2 fill_range zero makes zero-plain descriptor");
        check(get_refcount(file.text(), h, data1 / cluster, &refcount) && refcount == 0U,
              "qcow2 fill_range zero releases old data refcount");
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  byteio_read_at(&io.io, cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0U; }),
              "qcow2 fill_range zero reads zero");
        close_if_open(&io);
    }

    /* Zero writes to unallocated ranges allocate no metadata or data. */
    {
        TempFile file("qcow2-zero-unallocated", ".qcow2");
        img_instance io{};
        RawHeader h{};
        std::vector<std::uint8_t> zeros(static_cast<std::size_t>(cluster), 0U);
        std::uint64_t l1_entry = 1U;

        check(
            create_image(file.text(), disk_size, static_cast<std::uint32_t>(cluster),
                         IMG_OPEN_FLAG_MUST_CREATE, &io) == IMG_STATUS_OK,
            "qcow2 creates image for zero unallocated range");
        const std::uint64_t initial_file_size = file_size_of(file.text());

        check(byteio_write_at(&io.io, 5U * cluster, zeros.data(), zeros.size()) == BYTEIO_STATUS_OK &&
                  byteio_write_at(&io.io, 2U * cluster + 100U, zeros.data(), 128U) == BYTEIO_STATUS_OK &&
                  byteio_fill_range(&io.io, 6U * cluster, cluster, 0U) == BYTEIO_STATUS_OK,
              "qcow2 zero writes to unallocated ranges");
        img_instance_close(&io);

        check(read_raw_header(file.text(), &h) && get_l1(file.text(), h, 0U, &l1_entry) &&
                  l1_entry == 0U,
              "qcow2 zero writes leave L1 unallocated");
        check(file_size_of(file.text()) == initial_file_size,
              "qcow2 zero writes to unallocated ranges do not grow host file");
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 zero unallocated image validates");
    }

    /* Zero-allocated descriptors read zero, stay allocated, and release on write. */
    {
        TempFile file("qcow2-zero-alloc", ".qcow2");
        img_instance io{};
        RawHeader h{};
        L2Slot slot{};
        std::vector<std::uint8_t> pattern(static_cast<std::size_t>(cluster), 0xA5U);
        std::vector<std::uint8_t> zeros(static_cast<std::size_t>(cluster), 0U);
        std::vector<std::uint8_t> readback(static_cast<std::size_t>(cluster), 0U);

        check(
            create_image(file.text(), disk_size, static_cast<std::uint32_t>(cluster),
                         IMG_OPEN_FLAG_MUST_CREATE, &io) == IMG_STATUS_OK &&
                  byteio_write_at(&io.io, 0U, pattern.data(), pattern.size()) == BYTEIO_STATUS_OK,
              "qcow2 prepares zero-allocated test image");
        img_instance_close(&io);
        check(read_raw_header(file.text(), &h) && read_l2_slot(file.text(), h, 0U, &slot),
              "qcow2 reads zero-allocated base slot");
        const std::uint64_t data0 = slot.l2_raw & kL2OffsetMask;

        check(set_guest_l2(file.text(), h, 0U, data0 | 1ULL | (1ULL << 63)),
              "qcow2 patches zero-allocated descriptor");
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 accepts zero-allocated descriptor");

        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  byteio_read_at(&io.io, 0U, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0U; }),
              "qcow2 zero-allocated cluster reads zero");
        check(byteio_fill_range(&io.io, 10U, 100U, 0U) == BYTEIO_STATUS_OK,
              "qcow2 partial zero write on zero-allocated cluster");
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 partial zero on zero-alloc validates");
        check(read_l2_slot(file.text(), h, 0U, &slot) &&
                  slot.l2_raw == (data0 | 1ULL | (1ULL << 63)),
              "qcow2 partial zero keeps zero-allocated descriptor");
        std::uint16_t refcount = 0U;

        check(get_refcount(file.text(), h, data0 / cluster, &refcount) && refcount == 1U,
              "qcow2 partial zero keeps zero-allocated refcount");

        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK,
              "qcow2 reopens for partial nonzero write on zero-allocated cluster");
        {
            const std::uint8_t bytes[4] = { 9U, 8U, 7U, 6U };

            check(byteio_write_at(&io.io, 100U, bytes, sizeof(bytes)) == BYTEIO_STATUS_OK,
                  "qcow2 partial nonzero write on zero-allocated cluster");
        }
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 zero-alloc partial write validates");
        check(read_l2_slot(file.text(), h, 0U, &slot) && (slot.l2_raw & 1U) == 0U,
              "qcow2 zero-alloc partial nonzero write becomes normal");
        const std::uint64_t new_data = slot.l2_raw & kL2OffsetMask;
        check(new_data != data0 &&
                  get_refcount(file.text(), h, new_data / cluster, &refcount) && refcount == 1U &&
                  get_refcount(file.text(), h, data0 / cluster, &refcount) && refcount == 0U,
              "qcow2 zero-alloc partial write allocates fresh cluster and releases old");
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  byteio_read_at(&io.io, 0U, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  readback[99] == 0U && readback[100] == 9U && readback[103] == 6U &&
                  readback[104] == 0U,
              "qcow2 zero-alloc partial write contents");
        close_if_open(&io);

        /* Full zero write over zero-allocated releases the host cluster. */
        TempFile full("qcow2-zero-alloc-full", ".qcow2");
        img_instance full_io{};
        RawHeader fh{};
        L2Slot fslot{};

        check(create_image(full.text(), disk_size, static_cast<std::uint32_t>(cluster),
                           IMG_OPEN_FLAG_MUST_CREATE, &full_io) == IMG_STATUS_OK &&
                  byteio_write_at(&full_io.io, 0U, pattern.data(), pattern.size()) == BYTEIO_STATUS_OK,
              "qcow2 prepares zero-allocated full zero test");
        img_instance_close(&full_io);
        check(read_raw_header(full.text(), &fh) && read_l2_slot(full.text(), fh, 0U, &fslot),
              "qcow2 reads zero-alloc full test slot");
        const std::uint64_t full_data = fslot.l2_raw & kL2OffsetMask;

        check(set_guest_l2(full.text(), fh, 0U, full_data | 1ULL),
              "qcow2 patches uncopied zero-allocated descriptor");
        check(probe_image(full.text()) == IMG_STATUS_OK,
              "qcow2 accepts uncopied zero-allocated descriptor");
        check(open_default(full.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &full_io) == IMG_STATUS_OK &&
                  byteio_write_at(&full_io.io, 0U, zeros.data(), zeros.size()) == BYTEIO_STATUS_OK,
              "qcow2 full zero write over zero-allocated cluster");
        img_instance_close(&full_io);
        check(probe_image(full.text()) == IMG_STATUS_OK, "qcow2 zero-alloc full zero validates");
        check(read_l2_slot(full.text(), fh, 0U, &fslot) && fslot.l2_raw == 1U,
              "qcow2 zero-alloc full zero becomes zero-plain");
        check(get_refcount(full.text(), fh, full_data / cluster, &refcount) && refcount == 0U,
              "qcow2 zero-alloc full zero releases old cluster");
    }
}

void test_zero_cluster_cow_and_validation()
{
    /* Shared L2 table COW preserves zero descriptors and refcounts. */
    {
        TempFile file("qcow2-zero-l2-cow", ".qcow2");
        img_instance io{};
        RawHeader h{};
        const std::uint64_t cluster = 512U;
        const std::uint64_t disk_size = 65536U;
        std::vector<std::uint8_t> pattern(static_cast<std::size_t>(cluster), 0xCCU);
        std::vector<std::uint8_t> readback(static_cast<std::size_t>(cluster), 0U);

        check(
            create_image(file.text(), disk_size, static_cast<std::uint32_t>(cluster),
                         IMG_OPEN_FLAG_MUST_CREATE, &io) == IMG_STATUS_OK &&
                  byteio_write_at(&io.io, 0U, pattern.data(), pattern.size()) == BYTEIO_STATUS_OK,
              "qcow2 prepares shared L2 zero test");
        img_instance_close(&io);
        check(read_raw_header(file.text(), &h), "qcow2 reads shared L2 zero header");
        L2Slot slot0{};
        check(read_l2_slot(file.text(), h, 0U, &slot0), "qcow2 reads shared L2 zero slot");
        const std::uint64_t l2_offset = slot0.l2_offset;
        const std::uint64_t l1_raw = slot0.l1_raw;
        const std::uint64_t data0 = slot0.l2_raw & kL2OffsetMask;

        check(set_l2(file.text(), l2_offset, 1U, 1U) &&
                  set_l2(file.text(), l2_offset, 2U, data0 | 1ULL) &&
                  set_refcount(file.text(), h, data0 / cluster, 2U) &&
                  set_l1(file.text(), h, 1U, l1_raw) &&
                  set_refcount(file.text(), h, l2_offset / cluster, 2U),
              "qcow2 patches shared L2 with zero descriptors");
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 shared L2 zero image validates");

        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK,
              "qcow2 opens shared L2 zero image");
        check(byteio_read_at(&io.io, cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0U; }),
              "qcow2 shared L2 zero-plain reads zero");
        check(byteio_read_at(&io.io, 2U * cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0U; }),
              "qcow2 shared L2 zero-allocated reads zero");
        {
            const std::uint8_t bytes[4] = { 0x11U, 0x22U, 0x33U, 0x44U };

            check(byteio_write_at(&io.io, 2U * cluster + 10U, bytes, sizeof(bytes)) == BYTEIO_STATUS_OK,
                  "qcow2 writes shared L2 zero-allocated entry triggering COW");
        }
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 shared L2 zero COW validates");

        std::uint16_t refcount = 0U;
        L2Slot first{};
        L2Slot second{};
        check(read_l2_slot(file.text(), h, 0U, &first) &&
                  read_l2_slot(file.text(), h, 2U, &second),
              "qcow2 reads COW zero slots");
        check(get_refcount(file.text(), h, data0 / cluster, &refcount) && refcount == 3U,
              "qcow2 shared L2 zero COW data refcount is 3");
        check(second.l2_raw != 0U && (second.l2_raw & 1U) == 0U &&
                  (second.l2_raw & kL2OffsetMask) != data0,
              "qcow2 zero-alloc COW entry becomes fresh normal cluster");
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK,
              "qcow2 reopens shared L2 zero COW image");
        check(byteio_read_at(&io.io, 0U, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0xCCU; }),
              "qcow2 shared L2 zero COW preserves normal entry");
        check(byteio_read_at(&io.io, 2U * cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  readback[9] == 0U && readback[10] == 0x11U && readback[14] == 0U,
              "qcow2 zero-alloc COW entry reads zero surroundings and new bytes");
        check(byteio_read_at(&io.io, h.l2_entries() * cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0xCCU; }),
              "qcow2 shared L2 copy keeps original entry");
        close_if_open(&io);
    }

    /* Zero descriptor validation negatives. */
    {
        TempFile base("qcow2-zero-validate-base", ".qcow2");
        img_instance io{};
        RawHeader h{};
        const std::uint64_t cluster = 512U;
        const std::uint64_t disk_size = 32768U;
        std::vector<std::uint8_t> pattern(static_cast<std::size_t>(cluster), 0x5AU);

        check(
            create_image(base.text(), disk_size, static_cast<std::uint32_t>(cluster),
                         IMG_OPEN_FLAG_MUST_CREATE, &io) == IMG_STATUS_OK &&
                  byteio_write_at(&io.io, 0U, pattern.data(), pattern.size()) == BYTEIO_STATUS_OK,
              "qcow2 prepares zero validation base");
        img_instance_close(&io);
        check(read_raw_header(base.text(), &h), "qcow2 reads zero validation header");
        L2Slot slot{};
        check(read_l2_slot(base.text(), h, 0U, &slot), "qcow2 reads zero validation slot");
        const std::uint64_t l2_offset = slot.l2_offset;
        const std::uint64_t l2_cluster = l2_offset / cluster;
        const std::uint64_t data0 = slot.l2_raw & kL2OffsetMask;
        const std::uint64_t data_cluster = data0 / cluster;

        struct ZeroCase {
            const char* name;
            std::uint64_t raw;
            int refcount_delta; /* 0 keeps, -1 sets data refcount 0, +1 sets 2 */
            img_status expected;
        };
        const ZeroCase cases[] = {
            { "zero plain copied", 1ULL | (1ULL << 63), 0, IMG_STATUS_LAYOUT_ERROR },
            { "zero plain orphan attachment", 1ULL, 0, IMG_STATUS_LAYOUT_ERROR },
            { "zero alloc unaligned", (data0 + 512U) | 1ULL | (1ULL << 63), 0, IMG_STATUS_LAYOUT_ERROR },
            { "zero alloc beyond file", (200ULL * cluster) | 1ULL | (1ULL << 63), 0, IMG_STATUS_LAYOUT_ERROR },
            { "zero alloc overlaps l1", h.l1_offset | 1ULL | (1ULL << 63), 0, IMG_STATUS_LAYOUT_ERROR },
            { "zero alloc overlaps l2", l2_offset | 1ULL | (1ULL << 63), 0, IMG_STATUS_LAYOUT_ERROR },
            { "zero alloc overlaps refcount block", (2ULL * cluster) | 1ULL | (1ULL << 63), 0, IMG_STATUS_LAYOUT_ERROR },
            { "zero alloc refcount zero", data0 | 1ULL | (1ULL << 63), -1, IMG_STATUS_LAYOUT_ERROR },
            { "zero alloc refcount high", data0 | 1ULL | (1ULL << 63), 1, IMG_STATUS_LAYOUT_ERROR }
        };

        for (const ZeroCase& item : cases) {
            TempFile copy("qcow2-zero-case", ".qcow2");

            check(copy_file_to(base.text(), copy.path()), "qcow2 copies zero validation base");
            check(set_l2(copy.text(), l2_offset, 0U, item.raw), "qcow2 patches zero validation L2");
            if (item.refcount_delta < 0) {
                check(set_refcount(copy.text(), h, data_cluster, 0U), "qcow2 clears zero data refcount");
            } else if (item.refcount_delta > 0) {
                check(set_refcount(copy.text(), h, data_cluster, 2U), "qcow2 raises zero data refcount");
            }
            check(probe_image(copy.text()) == item.expected,
                  std::string("qcow2 zero validation: ") + item.name);
        }
        {
            TempFile shared("qcow2-zero-shared-valid", ".qcow2");

            check(copy_file_to(base.text(), shared.path()), "qcow2 copies base for shared zero-alloc");
            check(set_l2(shared.text(), l2_offset, 0U, data0 | 1ULL | (1ULL << 63)) &&
                      set_l2(shared.text(), l2_offset, 1U, data0 | 1ULL) &&
                      set_refcount(shared.text(), h, data_cluster, 2U),
                  "qcow2 patches two zero-allocated entries sharing one cluster");
            check(probe_image(shared.text()) == IMG_STATUS_OK,
                  "qcow2 accepts shared zero-allocated cluster with refcount 2");
        }
        {
            TempFile compressed("qcow2-zero-compressed", ".qcow2");

            check(copy_file_to(base.text(), compressed.path()), "qcow2 copies base for compressed zero case");
            check(set_l2(compressed.text(), l2_offset, 0U,
                         (data0 & ~(1ULL << 63)) | (1ULL << 62)),
                  "qcow2 patches compressed L2 entry");
            check(probe_image(compressed.text()) == IMG_STATUS_UNSUPPORTED,
                  "qcow2 still rejects compressed L2 entries");
        }
        (void)l2_cluster;
    }
}

void test_discard_and_reclaim()
{
    const std::uint64_t cluster = 512U;
    const std::uint64_t disk_size = 8U * cluster;

    /* Aligned discard releases data clusters and becomes zero-plain. */
    {
        TempFile file("qcow2-discard", ".qcow2");
        img_instance io{};
        RawHeader h{};
        std::vector<std::uint8_t> patterns[4];
        std::vector<std::uint8_t> readback(static_cast<std::size_t>(cluster), 0U);

        check(
            create_image(file.text(), disk_size, static_cast<std::uint32_t>(cluster),
                         IMG_OPEN_FLAG_MUST_CREATE, &io) == IMG_STATUS_OK,
            "qcow2 creates image for discard");
        for (std::uint64_t i = 0U; i < 4U; ++i) {
            patterns[i].assign(static_cast<std::size_t>(cluster), static_cast<std::uint8_t>(0x10U + i));
            check(byteio_write_at(&io.io, i * cluster, patterns[i].data(), patterns[i].size()) == BYTEIO_STATUS_OK,
                  "qcow2 writes discard cluster " + std::to_string(i));
        }
        img_instance_close(&io);
        check(read_raw_header(file.text(), &h), "qcow2 reads discard header");
        L2Slot slots[4]{};
        for (std::uint64_t i = 0U; i < 4U; ++i) {
            check(read_l2_slot(file.text(), h, i, &slots[i]) && slots[i].l2_raw != 0U,
                  "qcow2 reads discard slot " + std::to_string(i));
        }
        const std::uint64_t data1 = (slots[1].l2_raw & kL2OffsetMask) / cluster;
        const std::uint64_t data2 = (slots[2].l2_raw & kL2OffsetMask) / cluster;
        const std::uint64_t data3 = (slots[3].l2_raw & kL2OffsetMask) / cluster;
        const std::uint64_t file_size_before = file_size_of(file.text());

        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK,
              "qcow2 opens for discard");
        check(discard_range(&io, cluster, 2U * cluster) == IMG_STATUS_OK,
              "qcow2 discards two aligned clusters");
        check(discard_range(&io, 5U * cluster, cluster) == IMG_STATUS_OK,
              "qcow2 discards unallocated cluster");
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 discarded image validates");

        L2Slot after1{};
        L2Slot after2{};
        L2Slot after5{};
        check(read_l2_slot(file.text(), h, 1U, &after1) && after1.l2_raw == 1U &&
                  read_l2_slot(file.text(), h, 2U, &after2) && after2.l2_raw == 1U,
              "qcow2 discard makes zero-plain descriptors");
        check(read_l2_slot(file.text(), h, 5U, &after5) && after5.l2_raw == 0U,
              "qcow2 discard of unallocated cluster leaves entry unallocated");
        std::uint16_t refcount = 0U;
        check(get_refcount(file.text(), h, data1, &refcount) && refcount == 0U &&
                  get_refcount(file.text(), h, data2, &refcount) && refcount == 0U,
              "qcow2 discard releases old data cluster refcounts");
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK,
              "qcow2 reopens discarded image");
        check(byteio_read_at(&io.io, 0U, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0x10U; }),
              "qcow2 discard preserves other data");
        check(byteio_read_at(&io.io, cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0U; }) &&
                  byteio_read_at(&io.io, 2U * cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0U; }),
              "qcow2 discarded clusters read zero");
        check(discard_range(&io, 3U * cluster, cluster) == IMG_STATUS_OK,
              "qcow2 discards already zero-plain cluster");
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 repeated discard validates");

        /* Freed clusters are preferred by the next allocation. */
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  byteio_write_at(&io.io, 4U * cluster, patterns[0].data(), patterns[0].size()) == BYTEIO_STATUS_OK,
              "qcow2 writes after discard to recycle freed cluster");
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 recycled write validates");
        L2Slot reused{};
        check(read_l2_slot(file.text(), h, 4U, &reused) && reused.l2_raw != 0U,
              "qcow2 reads recycled slot");
        const std::uint64_t reused_cluster = (reused.l2_raw & kL2OffsetMask) / cluster;
        check(reused_cluster == data1 || reused_cluster == data2,
              "qcow2 allocator reuses a discarded data cluster");
        check(get_refcount(file.text(), h, reused_cluster, &refcount) && refcount == 1U,
              "qcow2 recycled cluster refcount is 1");
        check(file_size_of(file.text()) == file_size_before,
              "qcow2 recycling discarded cluster does not grow host file");
        (void)data3;
    }

    /* Discard zero-allocated cluster releases its host cluster. */
    {
        TempFile file("qcow2-discard-zero-alloc", ".qcow2");
        img_instance io{};
        RawHeader h{};
        std::vector<std::uint8_t> pattern(static_cast<std::size_t>(cluster), 0x77U);

        check(
            create_image(file.text(), disk_size, static_cast<std::uint32_t>(cluster),
                         IMG_OPEN_FLAG_MUST_CREATE, &io) == IMG_STATUS_OK &&
                  byteio_write_at(&io.io, 0U, pattern.data(), pattern.size()) == BYTEIO_STATUS_OK,
              "qcow2 prepares zero-alloc discard image");
        img_instance_close(&io);
        check(read_raw_header(file.text(), &h), "qcow2 reads zero-alloc discard header");
        L2Slot slot{};
        check(read_l2_slot(file.text(), h, 0U, &slot), "qcow2 reads zero-alloc discard slot");
        const std::uint64_t data0 = slot.l2_raw & kL2OffsetMask;

        check(set_guest_l2(file.text(), h, 0U, data0 | 1ULL | (1ULL << 63)),
              "qcow2 patches zero-alloc for discard");
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 zero-alloc discard base validates");
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  discard_range(&io, 0U, cluster) == IMG_STATUS_OK,
              "qcow2 discards zero-allocated cluster");
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 zero-alloc discard validates");
        L2Slot after{};
        std::uint16_t refcount = 0U;
        check(read_l2_slot(file.text(), h, 0U, &after) && after.l2_raw == 1U,
              "qcow2 discarded zero-alloc becomes zero-plain");
        check(get_refcount(file.text(), h, data0 / cluster, &refcount) && refcount == 0U,
              "qcow2 discarded zero-alloc releases host cluster");
    }

    /* Discard of shared data cluster and shared L2 table. */
    {
        TempFile file("qcow2-discard-shared", ".qcow2");
        img_instance io{};
        RawHeader h{};
        std::vector<std::uint8_t> pattern(static_cast<std::size_t>(cluster), 0x91U);
        std::vector<std::uint8_t> readback(static_cast<std::size_t>(cluster), 0U);

        check(
            create_image(file.text(), disk_size, static_cast<std::uint32_t>(cluster),
                         IMG_OPEN_FLAG_MUST_CREATE, &io) == IMG_STATUS_OK &&
                  byteio_write_at(&io.io, 0U, pattern.data(), pattern.size()) == BYTEIO_STATUS_OK &&
                  byteio_write_at(&io.io, cluster, pattern.data(), pattern.size()) == BYTEIO_STATUS_OK,
              "qcow2 prepares shared data discard image");
        img_instance_close(&io);
        check(read_raw_header(file.text(), &h), "qcow2 reads shared data discard header");
        L2Slot slot0{};
        L2Slot slot1{};
        check(read_l2_slot(file.text(), h, 0U, &slot0) && read_l2_slot(file.text(), h, 1U, &slot1),
              "qcow2 reads shared data discard slots");
        const std::uint64_t data0 = slot0.l2_raw & kL2OffsetMask;
        const std::uint64_t data1 = slot1.l2_raw & kL2OffsetMask;

        check(set_guest_l2(file.text(), h, 0U, data0 | (1ULL << 63)) &&
                  set_guest_l2(file.text(), h, 1U, data0) &&
                  set_refcount(file.text(), h, data0 / cluster, 2U) &&
                  set_refcount(file.text(), h, data1 / cluster, 0U),
              "qcow2 patches shared data for discard");
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 shared data discard base validates");
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  discard_range(&io, 0U, cluster) == IMG_STATUS_OK,
              "qcow2 discards one shared data reference");
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 shared data discard validates");
        L2Slot after0{};
        L2Slot after1{};
        std::uint16_t refcount = 0U;
        check(read_l2_slot(file.text(), h, 0U, &after0) && after0.l2_raw == 1U,
              "qcow2 shared data discard zeroes target entry");
        check(read_l2_slot(file.text(), h, 1U, &after1) && after1.l2_raw != 0U &&
                  (after1.l2_raw & kL2OffsetMask) == data0,
              "qcow2 shared data discard preserves other entry");
        check(get_refcount(file.text(), h, data0 / cluster, &refcount) && refcount == 1U,
              "qcow2 shared data discard decrements shared refcount to 1");
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  byteio_read_at(&io.io, cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0x91U; }),
              "qcow2 discard of shared data keeps other data readable");
        close_if_open(&io);
    }
    {
        TempFile file("qcow2-discard-shared-l2", ".qcow2");
        img_instance io{};
        RawHeader h{};
        const std::uint64_t l2_coverage = 64U * cluster;
        const std::uint64_t size = 2U * l2_coverage;
        std::vector<std::uint8_t> pattern(static_cast<std::size_t>(cluster), 0xABU);
        std::vector<std::uint8_t> readback(static_cast<std::size_t>(cluster), 0U);

        check(
            create_image(file.text(), size, static_cast<std::uint32_t>(cluster),
                         IMG_OPEN_FLAG_MUST_CREATE, &io) == IMG_STATUS_OK &&
                  byteio_write_at(&io.io, 0U, pattern.data(), pattern.size()) == BYTEIO_STATUS_OK,
              "qcow2 prepares shared L2 discard image");
        img_instance_close(&io);
        check(read_raw_header(file.text(), &h), "qcow2 reads shared L2 discard header");
        L2Slot slot0{};
        check(read_l2_slot(file.text(), h, 0U, &slot0), "qcow2 reads shared L2 discard slot");
        const std::uint64_t old_l2 = slot0.l2_offset;
        const std::uint64_t data0 = slot0.l2_raw & kL2OffsetMask;

        check(set_l1(file.text(), h, 1U, slot0.l1_raw) &&
                  set_refcount(file.text(), h, old_l2 / cluster, 2U),
              "qcow2 shares L2 table for discard");
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 shared L2 discard base validates");
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  discard_range(&io, 0U, cluster) == IMG_STATUS_OK,
              "qcow2 discards through shared L2 table");
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 shared L2 discard validates");
        L2Slot first{};
        L2Slot second{};
        std::uint16_t refcount = 0U;
        check(read_l2_slot(file.text(), h, 0U, &first) && first.l2_offset != old_l2 &&
                  first.l2_raw == 1U,
              "qcow2 shared L2 discard COWs table and zeroes first region");
        check(read_l2_slot(file.text(), h, 64U, &second) && second.l2_offset == old_l2 &&
                  (second.l2_raw & kL2OffsetMask) == data0,
              "qcow2 shared L2 discard keeps old table in second region");
        check(get_refcount(file.text(), h, old_l2 / cluster, &refcount) && refcount == 1U &&
                  get_refcount(file.text(), h, data0 / cluster, &refcount) && refcount == 1U,
              "qcow2 shared L2 discard refcounts");
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  byteio_read_at(&io.io, 0U, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0U; }) &&
                  byteio_read_at(&io.io, l2_coverage, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0xABU; }),
              "qcow2 shared L2 discard reads zero in first region and data in second");
        close_if_open(&io);
    }

    /* Discard boundary rules, tail exception, invalid arguments, read-only. */
    {
        TempFile file("qcow2-discard-bounds", ".qcow2");
        img_instance io{};
        RawHeader h{};
        const std::uint64_t tail_cluster = 1024U;
        const std::uint64_t size = 5U * tail_cluster + 512U;
        std::vector<std::uint8_t> pattern(static_cast<std::size_t>(tail_cluster), 0x3DU);
        std::vector<std::uint8_t> readback(static_cast<std::size_t>(tail_cluster), 0U);

        check(
            create_image(file.text(), size, static_cast<std::uint32_t>(tail_cluster),
                         IMG_OPEN_FLAG_MUST_CREATE, &io) == IMG_STATUS_OK &&
                  byteio_write_at(&io.io, 4U * tail_cluster, pattern.data(), pattern.size()) == BYTEIO_STATUS_OK &&
                  byteio_write_at(&io.io, 5U * tail_cluster, pattern.data(), 512U) == BYTEIO_STATUS_OK,
              "qcow2 prepares discard boundary image");
        img_instance_close(&io);

        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK,
              "qcow2 opens discard boundary image");
        check(discard_range(nullptr, 0U, tail_cluster) == IMG_STATUS_INVALID_ARGUMENT,
              "qcow2 discard rejects null io");
        {
            img_instance empty{};
            check(discard_range(&empty, 0U, tail_cluster) == IMG_STATUS_INVALID_ARGUMENT,
                  "qcow2 discard rejects null context");
        }
        check(discard_range(&io, size + 1U, 0U) == IMG_STATUS_INVALID_ARGUMENT,
              "qcow2 discard rejects offset past end");
        check(discard_range(&io, size, 1U) == IMG_STATUS_INVALID_ARGUMENT,
              "qcow2 discard rejects length past end");
        check(discard_range(&io, 0U, size + tail_cluster) == IMG_STATUS_INVALID_ARGUMENT,
              "qcow2 discard rejects oversized range");
        check(discard_range(&io, tail_cluster + 1U, tail_cluster) == IMG_STATUS_UNSUPPORTED,
              "qcow2 discard rejects unaligned offset");
        check(discard_range(&io, 0U, tail_cluster - 512U) == IMG_STATUS_UNSUPPORTED,
              "qcow2 discard rejects non-tail unaligned length");
        check(discard_range(&io, size, 0U) == IMG_STATUS_OK,
              "qcow2 zero-length discard at end succeeds");
        check(discard_range(&io, 1U, 0U) == IMG_STATUS_OK,
              "qcow2 zero-length discard inside disk succeeds");
        check(discard_range(&io, 0U, tail_cluster * 2U + 512U) == IMG_STATUS_UNSUPPORTED,
              "qcow2 discard rejects unaligned length not ending at disk end");
        check(discard_range(&io, 5U * tail_cluster, 512U) == IMG_STATUS_OK,
              "qcow2 discard accepts final partial cluster tail exception");
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 tail discard validates");
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  byteio_read_at(&io.io, 4U * tail_cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0x3DU; }) &&
                  byteio_read_at(&io.io, 5U * tail_cluster, readback.data(), 512U) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.begin() + 512, [](std::uint8_t v) { return v == 0U; }),
              "qcow2 tail discard zeroes final partial cluster and preserves previous cluster");
        img_instance_close(&io);

        check(open_default(file.text(), IMG_OPEN_FLAG_READ_ONLY, &io) == IMG_STATUS_OK,
              "qcow2 opens read-only for discard");
        check(discard_range(&io, 0U, tail_cluster) == IMG_STATUS_UNSUPPORTED,
              "qcow2 read-only discard returns unsupported");
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 read-only discard leaves image valid");
        (void)h;
    }
}

void test_resize_grow_shrink()
{
    /* Grow/shrink aligned and unaligned, preserve data, clear dropped tails. */
    {
        TempFile file("qcow2-resize-basic", ".qcow2");
        img_instance io{};
        RawHeader h{};
        const std::uint64_t cluster = 1024U;
        const std::uint64_t initial_size = 4U * cluster;
        std::vector<std::uint8_t> patterns[4];
        std::vector<std::uint8_t> readback(static_cast<std::size_t>(cluster), 0U);

        check(
            create_image(file.text(), initial_size, static_cast<std::uint32_t>(cluster),
                         IMG_OPEN_FLAG_MUST_CREATE, &io) == IMG_STATUS_OK,
            "qcow2 creates resize basic image");
        for (std::uint64_t i = 0U; i < 4U; ++i) {
            patterns[i].assign(static_cast<std::size_t>(cluster),
                               static_cast<std::uint8_t>(0x20U + i));
            check(byteio_write_at(&io.io, i * cluster, patterns[i].data(), patterns[i].size()) == BYTEIO_STATUS_OK,
                  "qcow2 writes resize pattern " + std::to_string(i));
        }
        img_instance_close(&io);
        check(read_raw_header(file.text(), &h) && h.virtual_size == initial_size,
              "qcow2 reads initial resize header");
        L2Slot original_slots[4]{};
        for (std::uint64_t i = 0U; i < 4U; ++i) {
            check(read_l2_slot(file.text(), h, i, &original_slots[i]),
                  "qcow2 reads original resize slot " + std::to_string(i));
        }
        const std::uint64_t original_data3 = (original_slots[3].l2_raw & kL2OffsetMask) / cluster;

        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK,
              "qcow2 opens resize basic image");
        check(img_instance_resize(&io, 8U * cluster) == IMG_STATUS_OK && io.io.size_bytes == 8U * cluster,
              "qcow2 grows aligned capacity");
        check(byteio_read_at(&io.io, 7U * cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0U; }),
              "qcow2 grown region reads zero");
        {
            std::vector<std::uint8_t> new_pattern(static_cast<std::size_t>(cluster), 0x66U);

            check(byteio_write_at(&io.io, 6U * cluster, new_pattern.data(), new_pattern.size()) == BYTEIO_STATUS_OK,
                  "qcow2 writes into grown region");
        }
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 grown image validates");
        check(read_raw_header(file.text(), &h) && h.virtual_size == 8U * cluster,
              "qcow2 grow updates header size");

        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK,
              "qcow2 reopens after grow");
        for (std::uint64_t i = 0U; i < 4U; ++i) {
            check(byteio_read_at(&io.io, i * cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                      std::all_of(readback.begin(), readback.end(),
                                  [patterns, i](std::uint8_t v) { return v == 0x20U + i; }),
                  "qcow2 grow preserves cluster " + std::to_string(i));
        }
        check(img_instance_resize(&io, 10U * cluster + 512U) == IMG_STATUS_OK &&
                  io.io.size_bytes == 10U * cluster + 512U,
              "qcow2 grows to non-cluster-aligned capacity");
        check(byteio_read_at(&io.io, 10U * cluster, readback.data(), 512U) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.begin() + 512,
                              [](std::uint8_t v) { return v == 0U; }),
              "qcow2 non-cluster-aligned tail reads zero");
        {
            std::vector<std::uint8_t> tail(512U, 0x7EU);

            check(byteio_write_at(&io.io, 10U * cluster, tail.data(), tail.size()) == BYTEIO_STATUS_OK,
                  "qcow2 writes non-cluster-aligned grown tail");
        }
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 non-cluster-aligned grow validates");
        check(read_raw_header(file.text(), &h), "qcow2 reads header after non-aligned grow");
        L2Slot slot10{};
        check(read_l2_slot(file.text(), h, 10U, &slot10) && slot10.l2_raw != 0U,
              "qcow2 reads grown tail slot");
        const std::uint64_t data10 = (slot10.l2_raw & kL2OffsetMask) / cluster;

        const std::uint64_t file_before_shrink = file_size_of(file.text());
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  img_instance_resize(&io, 6U * cluster + 512U) == IMG_STATUS_OK &&
                  io.io.size_bytes == 6U * cluster + 512U,
              "qcow2 shrinks to non-cluster-aligned capacity");
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 shrunk image validates");
        check(read_raw_header(file.text(), &h) && h.virtual_size == 6U * cluster + 512U,
              "qcow2 shrink updates header size");
        L2Slot slot6{};
        L2Slot slot7{};
        std::uint16_t refcount = 0U;
        check(read_l2_slot(file.text(), h, 6U, &slot6) && slot6.l2_raw != 0U &&
                  read_l2_slot(file.text(), h, 7U, &slot7) && slot7.l2_raw == 0U,
              "qcow2 shrink clears dropped L2 entry and keeps boundary cluster");
        check(get_refcount(file.text(), h, data10, &refcount) && refcount == 0U,
              "qcow2 shrink releases tail data cluster refcount");
        check(get_refcount(file.text(), h, original_data3, &refcount) && refcount == 1U,
              "qcow2 shrink keeps retained data cluster refcount");
        check(file_size_of(file.text()) <= file_before_shrink,
              "qcow2 shrink does not grow host file");
        check(file_size_of(file.text()) < file_before_shrink,
              "qcow2 shrink trims free host tail");
        {
            const std::uint64_t tail_guest = 6U * cluster + 512U - 512U;

            check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                      byteio_read_at(&io.io, tail_guest, readback.data(), 512U) == BYTEIO_STATUS_OK &&
                      std::all_of(readback.begin(), readback.begin() + 512,
                                  [](std::uint8_t v) { return v == 0x66U; }),
                  "qcow2 shrink preserves bytes before boundary");
            img_instance_close(&io);
        }
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  img_instance_resize(&io, 8U * cluster) == IMG_STATUS_OK,
              "qcow2 grows back after shrink");
        check(byteio_read_at(&io.io, 6U * cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.begin() + 512,
                              [](std::uint8_t v) { return v == 0x66U; }) &&
                  std::all_of(readback.begin() + 512, readback.end(),
                              [](std::uint8_t v) { return v == 0U; }),
              "qcow2 regrow keeps boundary prefix and zeros tail");
        check(byteio_read_at(&io.io, 7U * cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0U; }),
              "qcow2 regrow dropped cluster reads zero not stale data");
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 regrown image validates");

        /* Shrink below one cluster then regrow. */
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  img_instance_resize(&io, 512U) == IMG_STATUS_OK,
              "qcow2 shrinks below one cluster");
        {
            std::uint8_t prefix[512];

            check(byteio_read_at(&io.io, 0U, prefix, sizeof(prefix)) == BYTEIO_STATUS_OK &&
                      std::all_of(prefix, prefix + sizeof(prefix),
                                  [](std::uint8_t v) { return v == 0x20U; }),
                  "qcow2 sub-cluster shrink preserves prefix");
        }
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 sub-cluster shrink validates");
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  img_instance_resize(&io, 2U * cluster) == IMG_STATUS_OK,
              "qcow2 regrows after sub-cluster shrink");
        check(byteio_read_at(&io.io, 0U, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.begin() + 512,
                              [](std::uint8_t v) { return v == 0x20U; }) &&
                  std::all_of(readback.begin() + 512, readback.end(),
                              [](std::uint8_t v) { return v == 0U; }),
              "qcow2 regrow after sub-cluster shrink clears old tail");
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 post-subcluster regrow validates");
    }

    /* Growth that expands and relocates the L1 table. */
    {
        TempFile file("qcow2-resize-l1", ".qcow2");
        img_instance io{};
        RawHeader h{};
        const std::uint64_t cluster = 512U;
        const std::uint64_t initial_size = 1024U * 1024U;
        std::vector<std::uint8_t> pattern0(static_cast<std::size_t>(cluster), 0x41U);
        std::vector<std::uint8_t> pattern1(static_cast<std::size_t>(cluster), 0x42U);
        std::vector<std::uint8_t> readback(static_cast<std::size_t>(cluster), 0U);

        check(
            create_image(file.text(), initial_size, static_cast<std::uint32_t>(cluster),
                         IMG_OPEN_FLAG_MUST_CREATE, &io) == IMG_STATUS_OK,
            "qcow2 creates L1 growth image");
        check(byteio_write_at(&io.io, 0U, pattern0.data(), pattern0.size()) == BYTEIO_STATUS_OK &&
                  byteio_write_at(&io.io, 2047U * cluster, pattern1.data(), pattern1.size()) == BYTEIO_STATUS_OK,
              "qcow2 writes L1 growth data");
        img_instance_close(&io);
        check(read_raw_header(file.text(), &h), "qcow2 reads L1 growth header");
        const std::uint64_t old_l1_offset = h.l1_offset;
        const std::uint64_t old_l1_cluster = old_l1_offset / cluster;

        check(h.l1_size == 32U && old_l1_offset == 3U * cluster,
              "qcow2 initial L1 geometry for growth");
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  img_instance_resize(&io, 1536U * 1024U) == IMG_STATUS_OK,
              "qcow2 grows within existing L1 clusters");
        check(byteio_read_at(&io.io, 1024U * 1024U, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0U; }),
              "qcow2 in-place L1 growth region reads zero");
        check(byteio_write_at(&io.io, 1024U * 1024U, pattern0.data(), pattern0.size()) == BYTEIO_STATUS_OK,
              "qcow2 writes in-place grown region");
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 in-place L1 growth validates");
        check(read_raw_header(file.text(), &h) && h.l1_size == 48U &&
                  h.l1_offset == old_l1_offset,
              "qcow2 in-place L1 growth updates header");

        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  img_instance_resize(&io, 4U * 1024U * 1024U) == IMG_STATUS_OK,
              "qcow2 grows relocating L1 table");
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 relocated L1 image validates");
        check(read_raw_header(file.text(), &h) && h.l1_size == 128U &&
                  h.l1_offset != old_l1_offset && (h.l1_offset % cluster) == 0U,
              "qcow2 L1 relocation updates header");
        std::uint16_t refcount = 0U;
        const std::uint64_t new_l1_cluster = h.l1_offset / cluster;
        check(get_refcount(file.text(), h, old_l1_cluster, &refcount) && refcount == 0U,
              "qcow2 L1 relocation releases old L1 cluster");
        check(get_refcount(file.text(), h, new_l1_cluster, &refcount) && refcount == 1U &&
                  get_refcount(file.text(), h, new_l1_cluster + 1U, &refcount) && refcount == 1U,
              "qcow2 L1 relocation allocates two L1 clusters with refcount 1");
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK,
              "qcow2 reopens relocated L1 image");
        check(byteio_read_at(&io.io, 0U, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  readback[0] == 0x41U &&
                  byteio_read_at(&io.io, 2047U * cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  readback[0] == 0x42U &&
                  byteio_read_at(&io.io, 1024U * 1024U, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  readback[0] == 0x41U,
              "qcow2 relocated L1 preserves all existing data");
        check(byteio_write_at(&io.io, 8000U * cluster, pattern1.data(), pattern1.size()) == BYTEIO_STATUS_OK,
              "qcow2 writes near new capacity after L1 relocation");
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 post-relocation write validates");
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  byteio_read_at(&io.io, 8000U * cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  readback[0] == 0x42U,
              "qcow2 new capacity write reads back");
        close_if_open(&io);
    }

    /* Shrink with shared boundary data cluster performs COW, not in-place. */
    {
        TempFile file("qcow2-resize-shared-data", ".qcow2");
        img_instance io{};
        RawHeader h{};
        const std::uint64_t cluster = 1024U;
        const std::uint64_t size = 2U * cluster;
        std::vector<std::uint8_t> pattern(static_cast<std::size_t>(cluster), 0x55U);
        std::vector<std::uint8_t> readback(static_cast<std::size_t>(cluster), 0U);

        check(
            create_image(file.text(), size, static_cast<std::uint32_t>(cluster),
                         IMG_OPEN_FLAG_MUST_CREATE, &io) == IMG_STATUS_OK &&
                  byteio_write_at(&io.io, 0U, pattern.data(), pattern.size()) == BYTEIO_STATUS_OK,
              "qcow2 prepares shared data shrink image");
        img_instance_close(&io);
        check(read_raw_header(file.text(), &h), "qcow2 reads shared data shrink header");
        L2Slot slot0{};
        check(read_l2_slot(file.text(), h, 0U, &slot0), "qcow2 reads shared data shrink slot");
        const std::uint64_t old_data = slot0.l2_raw & kL2OffsetMask;

        check(set_l2(file.text(), slot0.l2_offset, 1U, old_data) &&
                  set_refcount(file.text(), h, old_data / cluster, 2U),
              "qcow2 shares boundary data cluster");
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 shared boundary data base validates");
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  img_instance_resize(&io, 512U) == IMG_STATUS_OK,
              "qcow2 shrinks with shared boundary data");
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 shared boundary shrink validates");
        L2Slot after{};
        std::uint16_t refcount = 0U;
        check(read_l2_slot(file.text(), h, 0U, &after) && (after.l2_raw & kL2OffsetMask) != old_data &&
                  (after.l2_raw & (1ULL << 63)) != 0U,
              "qcow2 shared boundary shrink COWs boundary data cluster");
        const std::uint64_t new_data = after.l2_raw & kL2OffsetMask;
        check(get_refcount(file.text(), h, old_data / cluster, &refcount) && refcount == 0U &&
                  get_refcount(file.text(), h, new_data / cluster, &refcount) && refcount == 1U,
              "qcow2 shared boundary shrink refcounts");
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  byteio_read_at(&io.io, 0U, readback.data(), 512U) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.begin() + 512,
                              [](std::uint8_t v) { return v == 0x55U; }),
              "qcow2 shared boundary shrink preserves prefix");
        img_instance_close(&io);
    }

    /* Shrink dropping an L1 entry that shares its L2 table with a kept entry. */
    {
        TempFile file("qcow2-resize-shared-l2", ".qcow2");
        img_instance io{};
        RawHeader h{};
        const std::uint64_t cluster = 512U;
        const std::uint64_t l2_coverage = 64U * cluster;
        const std::uint64_t size = 2U * l2_coverage;
        std::vector<std::uint8_t> pattern(static_cast<std::size_t>(cluster), 0x6DU);
        std::vector<std::uint8_t> readback(static_cast<std::size_t>(cluster), 0U);

        check(
            create_image(file.text(), size, static_cast<std::uint32_t>(cluster),
                         IMG_OPEN_FLAG_MUST_CREATE, &io) == IMG_STATUS_OK &&
                  byteio_write_at(&io.io, 0U, pattern.data(), pattern.size()) == BYTEIO_STATUS_OK,
              "qcow2 prepares shared L2 shrink image");
        img_instance_close(&io);
        check(read_raw_header(file.text(), &h), "qcow2 reads shared L2 shrink header");
        L2Slot slot0{};
        check(read_l2_slot(file.text(), h, 0U, &slot0), "qcow2 reads shared L2 shrink slot");
        const std::uint64_t l2_cluster = slot0.l2_offset / cluster;
        const std::uint64_t data0 = slot0.l2_raw & kL2OffsetMask;

        check(set_l1(file.text(), h, 1U, slot0.l1_raw) &&
                  set_refcount(file.text(), h, l2_cluster, 2U),
              "qcow2 shares L2 table for shrink");
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 shared L2 shrink base validates");
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  img_instance_resize(&io, l2_coverage) == IMG_STATUS_OK,
              "qcow2 shrinks across shared L2 table");
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 shared L2 shrink validates");
        std::uint64_t l1_second = 1U;
        std::uint16_t refcount = 0U;
        check(read_raw_header(file.text(), &h) && h.l1_size == 1U &&
                  get_l1(file.text(), h, 1U, &l1_second) && l1_second == 0U,
              "qcow2 shared L2 shrink clears dropped L1 entry");
        check(get_refcount(file.text(), h, l2_cluster, &refcount) && refcount == 1U &&
                  get_refcount(file.text(), h, (data0 / cluster), &refcount) && refcount == 1U,
              "qcow2 shared L2 shrink decrements L2 refcount only");
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  byteio_read_at(&io.io, 0U, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0x6DU; }),
              "qcow2 shared L2 shrink preserves kept data");
        close_if_open(&io);
    }
}

void test_resize_errors_and_external_compat()
{
    /* Resize rejects invalid arguments and read-only without changes. */
    {
        TempFile file("qcow2-resize-errors", ".qcow2");
        img_instance io{};
        RawHeader h{};
        const std::uint64_t cluster = 1024U;
        const std::uint64_t size = 2U * cluster;
        std::vector<std::uint8_t> pattern0(static_cast<std::size_t>(cluster), 0x31U);
        std::vector<std::uint8_t> pattern1(static_cast<std::size_t>(cluster), 0x32U);
        std::vector<std::uint8_t> readback(static_cast<std::size_t>(cluster), 0U);

        check(
            create_image(file.text(), size, static_cast<std::uint32_t>(cluster),
                         IMG_OPEN_FLAG_MUST_CREATE, &io) == IMG_STATUS_OK &&
                  byteio_write_at(&io.io, 0U, pattern0.data(), pattern0.size()) == BYTEIO_STATUS_OK &&
                  byteio_write_at(&io.io, cluster, pattern1.data(), pattern1.size()) == BYTEIO_STATUS_OK,
              "qcow2 prepares resize error image");
        img_instance_close(&io);
        const std::uint64_t file_before = file_size_of(file.text());
        check(read_raw_header(file.text(), &h), "qcow2 reads resize error header");
        const std::uint64_t header_before = h.virtual_size;

        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK,
              "qcow2 opens resize error image");
        check(img_instance_resize(&io, 0U) == IMG_STATUS_INVALID_ARGUMENT,
              "qcow2 resize rejects zero capacity");
        check(img_instance_resize(&io, 511U) == IMG_STATUS_INVALID_ARGUMENT &&
                  img_instance_resize(&io, size + 256U) == IMG_STATUS_INVALID_ARGUMENT,
              "qcow2 resize rejects non-512-aligned capacity");
        check(img_instance_resize(&io, UINT64_MAX) == IMG_STATUS_INVALID_ARGUMENT &&
                  img_instance_resize(&io, 1ULL << 63) == IMG_STATUS_INVALID_ARGUMENT,
              "qcow2 resize rejects integer overflow capacities");
        check(img_instance_resize(&io, 1ULL << 50) == IMG_STATUS_INVALID_ARGUMENT,
              "qcow2 resize rejects capacity beyond L1 limit");
        check(io.io.size_bytes == size, "qcow2 failed resize keeps reported size");
        check(img_instance_resize(&io, size) == IMG_STATUS_OK && io.io.size_bytes == size,
              "qcow2 resize to same size is a no-op");
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 failed resize leaves image valid");
        check(read_raw_header(file.text(), &h) && h.virtual_size == header_before,
              "qcow2 failed resize leaves header size unchanged");
        check(file_size_of(file.text()) == file_before,
              "qcow2 failed resize leaves host file size unchanged");

        check(open_default(file.text(), IMG_OPEN_FLAG_READ_ONLY, &io) == IMG_STATUS_OK,
              "qcow2 opens resize error image read-only");
        check(img_instance_resize(&io, size * 2U) == IMG_STATUS_UNSUPPORTED &&
                  img_instance_resize(&io, size) == IMG_STATUS_UNSUPPORTED,
              "qcow2 read-only resize returns unsupported");
        check(io.io.size_bytes == size, "qcow2 read-only failed resize keeps size");
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 read-only resize leaves image valid");
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  byteio_read_at(&io.io, 0U, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0x31U; }) &&
                  byteio_read_at(&io.io, cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0x32U; }),
              "qcow2 failed resize preserves data");
        close_if_open(&io);
    }

    /* QEMU-style sample: feature name table, zero descriptors, extra tail. */
    {
        TempFile file("qcow2-qemu-sample", ".qcow2");
        img_instance io{};
        RawHeader h{};
        const std::uint64_t cluster = 512U;
        const std::uint64_t size = 32U * cluster;
        std::vector<std::uint8_t> pattern0(static_cast<std::size_t>(cluster), 0x71U);
        std::vector<std::uint8_t> pattern1(static_cast<std::size_t>(cluster), 0x72U);
        std::vector<std::uint8_t> readback(static_cast<std::size_t>(cluster), 0U);

        check(
            create_image(file.text(), size, static_cast<std::uint32_t>(cluster),
                         IMG_OPEN_FLAG_MUST_CREATE, &io) == IMG_STATUS_OK &&
                  byteio_write_at(&io.io, 0U, pattern0.data(), pattern0.size()) == BYTEIO_STATUS_OK &&
                  byteio_write_at(&io.io, cluster, pattern1.data(), pattern1.size()) == BYTEIO_STATUS_OK,
              "qcow2 prepares QEMU-style sample base");
        img_instance_close(&io);
        check(read_raw_header(file.text(), &h), "qcow2 reads QEMU-style sample header");
        L2Slot slot0{};
        L2Slot slot1{};
        check(read_l2_slot(file.text(), h, 0U, &slot0) && read_l2_slot(file.text(), h, 1U, &slot1),
              "qcow2 reads QEMU-style sample slots");
        const std::uint64_t data0 = slot0.l2_raw & kL2OffsetMask;
        const std::uint64_t data1 = slot1.l2_raw & kL2OffsetMask;

        check(set_guest_l2(file.text(), h, 0U, data0 | 1ULL | (1ULL << 63)) &&
                  set_guest_l2(file.text(), h, 1U, 1ULL) &&
                  set_refcount(file.text(), h, data1 / cluster, 0U),
              "qcow2 patches QEMU-style zero descriptors");
        {
            std::uint8_t extension[56];

            std::memset(extension, 0, sizeof(extension));
            put_be32(extension + 0U, 0x6803f857U);
            put_be32(extension + 4U, 48U);
            put_be32(extension + 8U, 0U);
            put_be32(extension + 12U, 9U);
            std::memcpy(extension + 16U, "dirty bit", 9U);
            check(write_file_at(file.text(), h.header_length, extension, sizeof(extension)),
                  "qcow2 writes QEMU-style feature name table");
        }
        {
            std::FILE* stream = std::fopen(file.text().c_str(), "ab");
            std::uint8_t extra[77];

            std::memset(extra, 0, sizeof(extra));
            bool ok = stream != nullptr;

            if (ok) {
                ok = std::fwrite(extra, 1U, sizeof(extra), stream) == sizeof(extra);
                std::fclose(stream);
            }
            check(ok, "qcow2 appends QEMU-style non-cluster tail");
        }
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 opens QEMU-style sample");

        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  byteio_read_at(&io.io, 0U, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0U; }) &&
                  byteio_read_at(&io.io, cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0U; }),
              "qcow2 QEMU-style zero descriptors read zero");
        check(img_instance_resize(&io, 64U * cluster) == IMG_STATUS_OK,
              "qcow2 resizes QEMU-style sample");
        {
            std::vector<std::uint8_t> tail(512U, 0x5CU);

            check(byteio_write_at(&io.io, 40U * cluster, tail.data(), 512U) == BYTEIO_STATUS_OK,
                  "qcow2 writes QEMU-style grown sample");
        }
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 resized QEMU-style sample validates");
        {
            std::uint8_t ext_header[8];
            const std::uint64_t ext_offset = 112U;

            check(read_file_at(file.text(), ext_offset, ext_header, sizeof(ext_header)) &&
                      be32(ext_header) == 0x6803f857U && be32(ext_header + 4U) == 48U,
                  "qcow2 resize preserves QEMU-style header extension");
        }
        check(read_raw_header(file.text(), &h) && h.virtual_size == 64U * cluster,
              "qcow2 QEMU-style resize updates header size");
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  img_instance_resize(&io, size) == IMG_STATUS_OK,
              "qcow2 shrinks QEMU-style sample back");
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 shrunk QEMU-style sample validates");
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  byteio_read_at(&io.io, 40U * cluster, readback.data(), 512U) == BYTEIO_STATUS_OUT_OF_RANGE,
              "qcow2 QEMU-style sample grown offset is out of range after shrink");
        close_if_open(&io);
    }

    /* QEMU-style partial final L1 cluster file size supports grow and shrink. */
    {
        TempFile file("qcow2-partial-l1", ".qcow2");
        img_instance io{};
        RawHeader h{};
        const std::uint64_t cluster = 512U;
        const std::uint64_t size = 32U * cluster;
        std::vector<std::uint8_t> pattern(static_cast<std::size_t>(cluster), 0x84U);
        std::vector<std::uint8_t> readback(static_cast<std::size_t>(cluster), 0U);

        check(
            create_image(file.text(), size, static_cast<std::uint32_t>(cluster),
                         IMG_OPEN_FLAG_MUST_CREATE, &io) == IMG_STATUS_OK,
            "qcow2 creates partial L1 sample");
        img_instance_close(&io);
        check(read_raw_header(file.text(), &h), "qcow2 reads partial L1 header");
        {
            std::error_code error;

            std::filesystem::resize_file(file.path(), h.l1_offset + 8U, error);
            check(!error, "qcow2 truncates file to partial L1 cluster");
        }
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 opens partial L1 sample");
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  byteio_write_at(&io.io, 0U, pattern.data(), pattern.size()) == BYTEIO_STATUS_OK &&
                  byteio_write_at(&io.io, 30U * cluster, pattern.data(), pattern.size()) == BYTEIO_STATUS_OK,
              "qcow2 writes partial L1 sample");
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 written partial L1 sample validates");
        check(read_raw_header(file.text(), &h), "qcow2 re-reads partial L1 header");
        const std::uint64_t l1_offset = h.l1_offset;

        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  img_instance_resize(&io, 3U * size) == IMG_STATUS_OK,
              "qcow2 grows partial L1 sample in place");
        check(byteio_write_at(&io.io, 80U * cluster, pattern.data(), pattern.size()) == BYTEIO_STATUS_OK,
              "qcow2 writes grown partial L1 sample");
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 grown partial L1 sample validates");
        check(read_raw_header(file.text(), &h) && h.l1_offset == l1_offset && h.l1_size == 2U &&
                  h.virtual_size == 3U * size,
              "qcow2 partial L1 in-place grow header");
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  img_instance_resize(&io, size) == IMG_STATUS_OK,
              "qcow2 shrinks partial L1 sample");
        img_instance_close(&io);
        check(probe_image(file.text()) == IMG_STATUS_OK, "qcow2 shrunk partial L1 sample validates");
        check(open_default(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  byteio_read_at(&io.io, 0U, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0x84U; }) &&
                  byteio_read_at(&io.io, 30U * cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0x84U; }),
              "qcow2 partial L1 shrink preserves data");
        close_if_open(&io);
    }
}

void test_backing_header_and_format_parsing()
{
    TempDir dir("qcow2-backing-header");
    const std::string template_path = (dir.path() / "template.qcow2").string();
    const std::string raw_parent = (dir.path() / "base.raw").string();
    const std::string qcow_parent = (dir.path() / "base.qcow2").string();
    img_instance io{};
    std::vector<std::uint8_t> raw_data(4U * 4096U, 0x41U);
    CasePaths cases{dir.path(), "case-"};

    check(create_image(template_path, 32U * 4096U, 4096U, IMG_OPEN_FLAG_MUST_CREATE, &io) ==
              IMG_STATUS_OK,
          "qcow2 creates template for backing header tests");
    img_instance_close(&io);
    check(write_whole_file(raw_parent, raw_data), "qcow2 writes raw parent for header tests");
    check(create_image(qcow_parent, 4U * 4096U, 4096U, IMG_OPEN_FLAG_MUST_CREATE, &io) ==
              IMG_STATUS_OK,
          "qcow2 creates qcow2 parent for header tests");
    img_instance_close(&io);

    auto next_path = [&](void) { return cases.next(); };
    auto probe_crafted = [&](
        const std::vector<std::uint8_t>& name,
        const std::vector<std::uint8_t>* format,
        int format_copies,
        bool feature_table,
        img_status expected,
        const std::string& label) {
        const std::string path = next_path();

        check(craft_overlay(template_path, path, name, format, format_copies, feature_table),
              "qcow2 crafts overlay: " + label);
        check(probe_image(path) == expected, "qcow2 backing header: " + label);
        return path;
    };

    const std::vector<std::uint8_t> raw_format = bytes_of("raw");
    const std::vector<std::uint8_t> qcow2_format = bytes_of("qcow2");
    const std::vector<std::uint8_t> empty_format;
    const std::vector<std::uint8_t> unknown_format = bytes_of("qcow");
    const std::vector<std::uint8_t> nul_format = bytes_of(std::string("r\0w", 3U));
    const std::vector<std::uint8_t> base_raw = bytes_of("base.raw");
    const std::vector<std::uint8_t> base_qcow2 = bytes_of("base.qcow2");

    {
        const std::string good = probe_crafted(
            base_raw,
            &raw_format,
            1,
            false,
            IMG_STATUS_OK,
            "valid raw backing format extension");
        img_instance child{};
        std::uint8_t readback[16];

        check(open_default(good, IMG_OPEN_FLAG_OPEN_EXISTING, &child) == IMG_STATUS_OK &&
                  byteio_read_at(&child.io, 0U, readback, sizeof(readback)) == BYTEIO_STATUS_OK &&
                  std::all_of(readback, readback + sizeof(readback),
                              [](std::uint8_t v) { return v == 0x41U; }),
              "qcow2 crafted raw overlay reads raw parent");
        close_if_open(&child);
        RawHeader h{};

        check(read_raw_header(good, &h) && h.backing_offset == 136U && h.backing_size == 8U &&
                  h.virtual_size == 32U * 4096U && h.incompat == 0U && h.compat == 0U &&
                  h.autoclear == 0U,
              "qcow2 crafted overlay header fields");
        {
            std::uint8_t extension[32];

            check(read_file_at(good, 112U, extension, sizeof(extension)),
                  "qcow2 reads created overlay extension area");
            check(be32(extension) == 0xe2792acaU && be32(extension + 4U) == 3U &&
                      std::memcmp(extension + 8U, "raw", 3U) == 0,
                  "qcow2 BackingFormat extension encoding");
            check(be32(extension + 16U) == 0U && be32(extension + 20U) == 0U,
                  "qcow2 explicit END extension after BackingFormat");
            check(std::memcmp(extension + 24U, "base.raw", 8U) == 0,
                  "qcow2 backing name stored as raw bytes without NUL dependency");
        }
    }
    {
        const std::string qemu_style = probe_crafted(
            base_raw,
            &raw_format,
            1,
            true,
            IMG_STATUS_OK,
            "QEMU-style feature name table plus BackingFormat");
        img_instance child{};
        std::uint8_t readback[8];

        check(open_default(qemu_style, IMG_OPEN_FLAG_OPEN_EXISTING, &child) == IMG_STATUS_OK &&
                  byteio_read_at(&child.io, 0U, readback, sizeof(readback)) == BYTEIO_STATUS_OK &&
                  readback[0] == 0x41U,
              "qcow2 QEMU-style overlay reads backing data");
        close_if_open(&child);
    }
    {
        const std::string path = next_path();
        RawHeader h{};

        check(craft_overlay(template_path, path, base_raw, &raw_format, 1, false),
              "qcow2 crafts overlay for non-NUL name test");
        check(read_raw_header(path, &h), "qcow2 reads crafted overlay header");
        check(patch_u8(path, h.backing_offset + h.backing_size, static_cast<std::uint8_t>('X')),
              "qcow2 writes nonzero byte immediately after backing name");
        check(probe_image(path) == IMG_STATUS_OK,
              "qcow2 does not require NUL-terminated backing name");
    }
    {
        probe_crafted(
            base_raw,
            nullptr,
            0,
            false,
            IMG_STATUS_UNSUPPORTED,
            "missing BackingFormat extension");
        probe_crafted(
            base_raw,
            &unknown_format,
            1,
            false,
            IMG_STATUS_UNSUPPORTED,
            "unknown BackingFormat name");
        probe_crafted(
            base_raw,
            &empty_format,
            1,
            false,
            IMG_STATUS_LAYOUT_ERROR,
            "zero-length BackingFormat extension");
        probe_crafted(
            base_raw,
            &nul_format,
            1,
            false,
            IMG_STATUS_LAYOUT_ERROR,
            "BackingFormat containing NUL");
        probe_crafted(
            base_raw,
            &raw_format,
            2,
            false,
            IMG_STATUS_LAYOUT_ERROR,
            "duplicate BackingFormat extension");
    }
    {
        {
            const std::string path = next_path();

            check(craft_overlay(template_path, path, base_raw, &raw_format, 1, false),
                  "qcow2 crafts overlay for header field cases");
            check(patch_u64(path, 8U, 4096U) && probe_image(path) == IMG_STATUS_LAYOUT_ERROR,
                  "qcow2 rejects backing offset at cluster boundary");
        }
        {
            const std::string path = next_path();

            check(craft_overlay(template_path, path, base_raw, &raw_format, 1, false) &&
                      patch_u64(path, 8U, 100U),
                  "qcow2 crafts overlay for header offset inside header");
            check(probe_image(path) == IMG_STATUS_LAYOUT_ERROR,
                  "qcow2 rejects backing offset inside header");
        }
        {
            const std::string path = next_path();

            check(craft_overlay(template_path, path, base_raw, &raw_format, 1, false) &&
                      patch_u32(path, 16U, 1024U),
                  "qcow2 crafts overlay for oversized backing name");
            check(probe_image(path) == IMG_STATUS_LAYOUT_ERROR,
                  "qcow2 rejects backing name larger than 1023 bytes");
        }
        {
            const std::string path = next_path();

            check(craft_overlay(template_path, path, base_raw, &raw_format, 1, false) &&
                      patch_u32(path, 16U, 0U),
                  "qcow2 crafts overlay for zero backing name size");
            check(probe_image(path) == IMG_STATUS_LAYOUT_ERROR,
                  "qcow2 rejects backing name size zero with nonzero offset");
        }
        {
            const std::string path = next_path();

            check(craft_overlay(template_path, path, base_raw, &raw_format, 1, false) &&
                      patch_u64(path, 8U, 4092U),
                  "qcow2 crafts overlay for crossing backing name");
            check(probe_image(path) == IMG_STATUS_LAYOUT_ERROR,
                  "qcow2 rejects backing name crossing first cluster end");
        }
        {
            const std::string path = next_path();

            check(craft_overlay(template_path, path, base_raw, &raw_format, 1, false) &&
                      patch_u64(path, 8U, 128U),
                  "qcow2 crafts overlay for overlapping backing offset");
            check(probe_image(path) == IMG_STATUS_LAYOUT_ERROR,
                  "qcow2 rejects backing offset overlapping header extensions");
        }
        {
            const std::string path = next_path();

            check(craft_overlay(template_path, path, base_raw, &raw_format, 1, false) &&
                      patch_u32(path, 128U, 0x12345678U),
                  "qcow2 crafts overlay for missing END before backing name");
            check(probe_image(path) == IMG_STATUS_LAYOUT_ERROR,
                  "qcow2 rejects extension area missing END before backing name");
        }
        {
            const std::string path = next_path();

            check(craft_overlay(template_path, path, base_raw, &raw_format, 1, false) &&
                      patch_u32(path, 116U, 1000U),
                  "qcow2 crafts overlay for extension length overflow");
            check(probe_image(path) == IMG_STATUS_LAYOUT_ERROR,
                  "qcow2 rejects BackingFormat extension length overflow");
        }
    }
    {
        probe_crafted(
            { static_cast<std::uint8_t>('b'), static_cast<std::uint8_t>('a'), 0x01U,
              static_cast<std::uint8_t>('d') },
            &raw_format,
            1,
            false,
            IMG_STATUS_UNSUPPORTED,
            "backing name with control character");
        probe_crafted(
            { static_cast<std::uint8_t>('b'), static_cast<std::uint8_t>('a'), 0x00U,
              static_cast<std::uint8_t>('d') },
            &raw_format,
            1,
            false,
            IMG_STATUS_UNSUPPORTED,
            "backing name with NUL byte");
        probe_crafted(
            { 0xffU, static_cast<std::uint8_t>('a') },
            &raw_format,
            1,
            false,
            IMG_STATUS_UNSUPPORTED,
            "backing name with invalid UTF-8");
        probe_crafted(
            base_raw,
            &qcow2_format,
            1,
            false,
            IMG_STATUS_LAYOUT_ERROR,
            "declared qcow2 backing pointing at raw file");
    }
    {
        const std::string raw_over_qcow = probe_crafted(
            base_qcow2,
            &raw_format,
            1,
            false,
            IMG_STATUS_OK,
            "declared raw backing pointing at qcow2 file");
        img_instance child{};
        std::uint8_t magic[4];

        check(open_default(raw_over_qcow, IMG_OPEN_FLAG_OPEN_EXISTING, &child) == IMG_STATUS_OK &&
                  byteio_read_at(&child.io, 0U, magic, sizeof(magic)) == BYTEIO_STATUS_OK &&
                  magic[0] == 0x51U && magic[1] == 0x46U && magic[2] == 0x49U &&
                  magic[3] == 0xfbU,
              "qcow2 raw backing is read as raw bytes without format probing");
        close_if_open(&child);
    }
    {
        const std::string path = next_path();

        check(craft_overlay(template_path, path, base_raw, &raw_format, 1, false) &&
                  patch_u64(path, 72U, 1ULL),
              "qcow2 patches dirty bit on backing overlay");
        check(probe_image(path) == IMG_STATUS_UNSUPPORTED,
              "qcow2 still rejects unsupported features on backing overlay");
        const std::string lazy_path = next_path();

        check(craft_overlay(template_path, lazy_path, base_raw, &raw_format, 1, false),
              "qcow2 crafts overlay for lazy refcounts");
        check(patch_u64(lazy_path, 80U, 1ULL), "qcow2 patches lazy refcounts on backing overlay");
        check(probe_image(lazy_path) == IMG_STATUS_UNSUPPORTED,
              "qcow2 rejects lazy refcounts on backing overlay");
    }
    {
        probe_crafted(
            bytes_of("missing.raw"),
            &raw_format,
            1,
            false,
            IMG_STATUS_NOT_FOUND,
            "missing raw backing file");
        probe_crafted(
            bytes_of("missing.qcow2"),
            &qcow2_format,
            1,
            false,
            IMG_STATUS_NOT_FOUND,
            "missing qcow2 backing file");
        std::filesystem::create_directories(dir.path() / "somedir");
        probe_crafted(
            bytes_of("somedir"),
            &raw_format,
            1,
            false,
            IMG_STATUS_UNSUPPORTED,
            "backing path resolves to a directory");
    }
}

void test_backing_path_policy()
{
    TempDir dir("qcow2-backing-policy");
    TempDir outside("qcow2-backing-outside");
    const std::string template_path = (dir.path() / "template.qcow2").string();
    img_instance io{};
    CasePaths cases{dir.path(), "policy-"};

    check(create_image(template_path, 32U * 4096U, 4096U, IMG_OPEN_FLAG_MUST_CREATE, &io) ==
              IMG_STATUS_OK,
          "qcow2 creates template for path policy");
    img_instance_close(&io);
    check(write_whole_file((dir.path() / "base.raw").string(),
                           std::vector<std::uint8_t>(4U * 4096U, 0x42U)),
          "qcow2 writes path policy raw parent");
    check(std::filesystem::create_directories(dir.path() / "sub"),
          "qcow2 creates subdirectory for path policy");
    check(write_whole_file((dir.path() / "sub" / "child.raw").string(),
                           std::vector<std::uint8_t>(4U * 4096U, 0x43U)),
          "qcow2 writes subdirectory raw parent");
    check(write_whole_file((outside.path() / "base.raw").string(),
                           std::vector<std::uint8_t>(4U * 4096U, 0x44U)),
          "qcow2 writes outside raw parent");
    check(write_whole_file((outside.path() / "file.raw").string(),
                           std::vector<std::uint8_t>(4U * 4096U, 0x45U)),
          "qcow2 writes outside file symlink target");

    const std::vector<std::uint8_t> raw_format = bytes_of("raw");
    auto next_path = [&](void) { return cases.next(); };
    auto check_rejected = [&](const std::vector<std::uint8_t>& name, const std::string& label) {
        const std::string path = next_path();

        check(craft_overlay(template_path, path, name, &raw_format, 1, false),
              "qcow2 crafts path policy overlay: " + label);
        check(probe_image(path) == IMG_STATUS_UNSUPPORTED,
              "qcow2 path policy rejects " + label);
    };

    check_rejected(bytes_of("/absolute.raw"), "POSIX absolute path");
    check_rejected(bytes_of("C:/drive.raw"), "Windows drive path with slash");
    check_rejected(bytes_of("C:\\drive.raw"), "Windows drive path with backslash");
    check_rejected(bytes_of("\\\\server\\share\\file.raw"), "UNC path");
    check_rejected(bytes_of("//server/share/file.raw"), "POSIX-style UNC path");
    check_rejected(bytes_of("\\\\?\\C:\\file.raw"), "Windows device path");
    check_rejected(bytes_of("http://example.invalid/base.raw"), "protocol URL");
    check_rejected(bytes_of("file:base.raw"), "file protocol");
    check_rejected(bytes_of(".."), "parent directory component");
    check_rejected(bytes_of("../base.raw"), "parent traversal");
    check_rejected(bytes_of("sub/../base.raw"), "nested parent traversal");
    check_rejected(bytes_of("sub/.."), "trailing parent component");
    check_rejected(bytes_of("a/../../base.raw"), "double parent traversal");
    check_rejected(bytes_of(std::string("base\x01.raw")), "control character 0x01");
    check_rejected(bytes_of(std::string("base\x7f.raw")), "DEL control character");
    check_rejected(bytes_of(std::string("base\0.raw", 9U)), "embedded NUL");
    check_rejected(std::vector<std::uint8_t>{ 0x80U, 0x41U }, "invalid UTF-8 byte");
    check_rejected(bytes_of("CON"), "reserved device name CON");
    check_rejected(bytes_of("com1.raw"), "reserved device name COM1");
    check_rejected(bytes_of("base."), "component with trailing dot");
    check_rejected(bytes_of("base "), "component with trailing space");
    check_rejected(bytes_of("a:b.raw"), "colon in component");
    check_rejected(bytes_of("base?.raw"), "wildcard character");
    check_rejected(bytes_of("sub//child.raw"), "empty path component");
    check_rejected(bytes_of("sub/child.raw/"), "trailing separator");
    check_rejected(bytes_of("escaped\\..\\base.raw"), "backslash parent traversal");

    {
        std::string link_name = "escape";
        const std::filesystem::path link_path = dir.path() / link_name;
        const bool linked = make_directory_link(link_path, outside.path());

        if (linked) {
            check_rejected(bytes_of("escape/base.raw"), "directory symlink escape");
        } else {
            std::cout << "SKIP: directory symlink creation unavailable\n";
        }
    }
    {
        const std::filesystem::path link_path = dir.path() / "file-link.raw";
        const bool linked = make_file_link(link_path, outside.path() / "file.raw");

        if (linked) {
            check_rejected(bytes_of("file-link.raw"), "file symlink escape");
        } else {
            std::cout << "SKIP: file symlink creation unavailable\n";
        }
    }
    {
        const std::filesystem::path link_path = dir.path() / "inside-link.raw";
        const bool linked = make_file_link(link_path, dir.path() / "sub" / "child.raw");

        if (linked) {
            check_rejected(bytes_of("inside-link.raw"), "symlink inside root");
        } else {
            std::cout << "SKIP: inside file symlink creation unavailable\n";
        }
    }

    {
        const std::string path = next_path();

        check(craft_overlay(template_path, path, bytes_of("sub/child.raw"), &raw_format, 1, false),
              "qcow2 crafts subdirectory backing overlay");
        img_instance child{};
        std::uint8_t readback[8];

        check(open_default(path, IMG_OPEN_FLAG_OPEN_EXISTING, &child) == IMG_STATUS_OK &&
                  byteio_read_at(&child.io, 0U, readback, sizeof(readback)) == BYTEIO_STATUS_OK &&
                  readback[0] == 0x43U,
              "qcow2 allows restricted relative path in subdirectory");
        close_if_open(&child);
        const std::string dotted = next_path();

        check(craft_overlay(template_path, dotted, bytes_of("./sub/child.raw"), &raw_format, 1, false),
              "qcow2 crafts dotted relative backing overlay");
        check(probe_image(dotted) == IMG_STATUS_OK,
              "qcow2 normalizes current-directory component away");
    }
    {
        const std::string path = next_path();

        check(craft_overlay(template_path, path, bytes_of("missing.raw"), &raw_format, 1, false),
              "qcow2 crafts missing parent overlay");
        check(probe_image(path) == IMG_STATUS_NOT_FOUND,
              "qcow2 path policy reports missing parent as NOT_FOUND");
    }
    {
        const std::string path = next_path();

        check(std::filesystem::create_directories(dir.path() / "somedir"),
              "qcow2 creates directory for path policy");
        check(craft_overlay(template_path, path, bytes_of("somedir"), &raw_format, 1, false),
              "qcow2 crafts directory-as-parent overlay");
        check(probe_image(path) == IMG_STATUS_UNSUPPORTED,
              "qcow2 path policy rejects directory as backing file");
    }
}

void test_backing_chain_read_and_cow()
{
    const std::uint64_t cluster = 4096U;

    /* Raw backing file: reads, partial write COW, zero/discard masking. */
    {
        TempDir dir("qcow2-backing-raw");
        const std::string raw_path = (dir.path() / "base.raw").string();
        const std::string child_path = (dir.path() / "child.qcow2").string();
        const std::uint64_t raw_size = 4U * cluster;
        const std::uint64_t child_size = 6U * cluster;
        std::vector<std::uint8_t> raw_data(static_cast<std::size_t>(raw_size), 0U);
        std::vector<std::uint8_t> readback(static_cast<std::size_t>(cluster), 0U);
        img_instance io{};
        RawHeader h{};
        L2Slot slot{};

        for (std::uint64_t index = 0U; index < 4U; ++index) {
            std::fill(
                raw_data.begin() + static_cast<std::ptrdiff_t>(index * cluster),
                raw_data.begin() + static_cast<std::ptrdiff_t>((index + 1U) * cluster),
                static_cast<std::uint8_t>(0xa0U + index));
        }
        check(write_whole_file(raw_path, raw_data), "qcow2 writes raw backing data");
        const std::vector<std::uint8_t> raw_snapshot = read_whole_file(raw_path);

        check(create_overlay(
                  child_path,
                  child_size,
                  static_cast<std::uint32_t>(cluster),
                  "base.raw",
                  "raw",
                  "",
                  IMG_OPEN_FLAG_MUST_CREATE,
                  &io) == IMG_STATUS_OK,
              "qcow2 creates raw-backed overlay through internal API");
        check(io.io.size_bytes == child_size, "qcow2 raw-backed overlay logical size");
        check(read_raw_header(child_path, &h) && h.backing_offset == 136U &&
                  h.backing_size == 8U && h.cluster_size() == cluster,
              "qcow2 raw-backed overlay header layout");
        check(std::memcmp(read_whole_file(child_path).data() + 136U, "base.raw", 8U) == 0,
              "qcow2 raw-backed overlay stores backing name");
        check(read_whole_file(raw_path) == raw_snapshot, "qcow2 overlay creation does not modify raw parent");

        check(byteio_read_at(&io.io, 0U, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0xa0U; }),
              "qcow2 raw-backed overlay reads backing cluster");
        check(byteio_read_at(&io.io, 4U * cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0U; }),
              "qcow2 read beyond raw backing size is zero");
        {
            const std::uint8_t bytes[4] = { 1U, 2U, 3U, 4U };

            check(byteio_write_at(&io.io, cluster + 100U, bytes, sizeof(bytes)) == BYTEIO_STATUS_OK,
                  "qcow2 partial write to unallocated overlay cluster");
        }
        {
            const std::uint8_t zeros[4] = { 0U, 0U, 0U, 0U };

            check(byteio_write_at(&io.io, 2U * cluster + 200U, zeros, sizeof(zeros)) == BYTEIO_STATUS_OK,
                  "qcow2 partial zero write copies backing background");
        }
        check(byteio_fill_range(&io.io, 3U * cluster, cluster, 0U) == BYTEIO_STATUS_OK,
              "qcow2 full zero write over unallocated backed cluster");
        {
            const std::uint8_t bytes[4] = { 5U, 6U, 7U, 8U };

            check(byteio_write_at(&io.io, 4U * cluster + 10U, bytes, sizeof(bytes)) == BYTEIO_STATUS_OK,
                  "qcow2 partial write beyond raw backing capacity");
        }
        {
            std::vector<std::uint8_t> full(static_cast<std::size_t>(cluster), 0x5cU);

            check(byteio_write_at(&io.io, 5U * cluster, full.data(), full.size()) == BYTEIO_STATUS_OK,
                  "qcow2 full nonzero write to unallocated backed cluster");
        }
        check(byteio_read_at(&io.io, cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  readback[99] == 0xa1U && readback[100] == 1U && readback[103] == 4U &&
                  readback[104] == 0xa1U,
              "qcow2 partial write preserves backing bytes around new data");
        check(byteio_read_at(&io.io, 2U * cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  readback[199] == 0xa2U && readback[200] == 0U && readback[203] == 0U &&
                  readback[204] == 0xa2U,
              "qcow2 partial zero write preserves backing bytes around zero range");
        check(byteio_read_at(&io.io, 3U * cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0U; }),
              "qcow2 full zero write masks backing data");
        check(byteio_read_at(&io.io, 4U * cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  readback[9] == 0U && readback[10] == 5U && readback[13] == 8U &&
                  readback[14] == 0U,
              "qcow2 partial write beyond backing uses zero background");
        check(byteio_read_at(&io.io, 5U * cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0x5cU; }),
              "qcow2 full nonzero write reads back");
        check(img_instance_resize(&io, child_size * 2U) == IMG_STATUS_UNSUPPORTED &&
                  img_instance_resize(&io, child_size) == IMG_STATUS_UNSUPPORTED &&
                  io.io.size_bytes == child_size,
              "qcow2 resize on backed overlay returns UNSUPPORTED without size change");
        img_instance_close(&io);
        check(read_whole_file(raw_path) == raw_snapshot,
              "qcow2 child writes never modify raw parent");
        check(probe_image(child_path) == IMG_STATUS_OK, "qcow2 raw-backed overlay validates after writes");
        check(read_raw_header(child_path, &h) && read_l2_slot(child_path, h, 3U, &slot) &&
                  slot.l2_raw == 1U,
              "qcow2 full zero on backed unallocated cluster becomes zero-plain");

        check(open_default(child_path, IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK,
              "qcow2 reopens raw-backed overlay");
        check(byteio_read_at(&io.io, cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  readback[99] == 0xa1U && readback[100] == 1U && readback[104] == 0xa1U,
              "qcow2 raw-backed COW persists after reopen");
        {
            const std::uint8_t bytes[4] = { 9U, 9U, 9U, 9U };

            check(byteio_write_at(&io.io, 3U * cluster + 20U, bytes, sizeof(bytes)) == BYTEIO_STATUS_OK,
                  "qcow2 partial write into zero-plain backed cluster");
        }
        img_instance_close(&io);
        check(probe_image(child_path) == IMG_STATUS_OK,
              "qcow2 zero-plain partial write image validates");
        check(open_default(child_path, IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  byteio_read_at(&io.io, 3U * cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  readback[19] == 0U && readback[20] == 9U && readback[24] == 0U,
              "qcow2 zero-plain partial write does not fall back to backing");
        check(discard_range(&io, 2U * cluster, cluster) == IMG_STATUS_OK,
              "qcow2 discard on backed overlay cluster");
        img_instance_close(&io);
        check(probe_image(child_path) == IMG_STATUS_OK, "qcow2 discard on overlay validates");
        check(read_raw_header(child_path, &h) && read_l2_slot(child_path, h, 2U, &slot) &&
                  slot.l2_raw == 1U,
              "qcow2 discard on overlay creates zero-plain descriptor");
        check(open_default(child_path, IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  byteio_read_at(&io.io, 2U * cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0U; }),
              "qcow2 discarded overlay cluster reads zero not backing");
        close_if_open(&io);
        check(read_whole_file(raw_path) == raw_snapshot,
              "qcow2 discard and zero writes leave raw parent unchanged");

        /* Zero-allocated child cluster reads zero and ignores backing. */
        check(read_raw_header(child_path, &h) && read_l2_slot(child_path, h, 1U, &slot) &&
                  (slot.l2_raw & 1U) == 0U,
              "qcow2 reads normal backed child slot before zero-alloc test");
        const std::uint64_t data1 = slot.l2_raw & kL2OffsetMask;

        check(set_guest_l2(child_path, h, 1U, data1 | 1ULL | (1ULL << 63)),
              "qcow2 patches zero-allocated descriptor on overlay");
        check(probe_image(child_path) == IMG_STATUS_OK,
              "qcow2 zero-allocated overlay descriptor validates");
        check(open_default(child_path, IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  byteio_read_at(&io.io, cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0U; }),
              "qcow2 zero-allocated cluster on overlay does not fall back to backing");
        {
            const std::uint8_t bytes[4] = { 7U, 7U, 7U, 7U };

            check(byteio_write_at(&io.io, cluster + 30U, bytes, sizeof(bytes)) == BYTEIO_STATUS_OK,
                  "qcow2 partial nonzero write on zero-allocated overlay cluster");
        }
        img_instance_close(&io);
        check(probe_image(child_path) == IMG_STATUS_OK,
              "qcow2 zero-allocated overlay write validates");
        check(open_default(child_path, IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  byteio_read_at(&io.io, cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  readback[29] == 0U && readback[30] == 7U && readback[34] == 0U,
              "qcow2 zero-allocated overlay partial write uses zero background");
        close_if_open(&io);
        check(read_whole_file(raw_path) == raw_snapshot,
              "qcow2 zero-allocated overlay COW leaves raw parent unchanged");

        /* Parent data change is observed for unallocated child regions. */
        {
            std::uint8_t replacement[16];

            std::memset(replacement, 0xee, sizeof(replacement));
            check(write_file_at(raw_path, 0U, replacement, sizeof(replacement)),
                  "qcow2 modifies raw backing content");
        }
        {
            const std::vector<std::uint8_t> changed_snapshot = read_whole_file(raw_path);

            check(open_default(child_path, IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                      byteio_read_at(&io.io, 0U, readback.data(), 16U) == BYTEIO_STATUS_OK &&
                      readback[0] == 0xeeU && readback[15] == 0xeeU,
                  "qcow2 unallocated overlay region observes changed raw parent");
            check(discard_range(&io, 0U, cluster) == IMG_STATUS_OK,
                  "qcow2 discards unallocated backed cluster with no L2 table");
            img_instance_close(&io);
            check(probe_image(child_path) == IMG_STATUS_OK,
                  "qcow2 overlay discard on unallocated cluster validates");
            check(read_raw_header(child_path, &h) && read_l2_slot(child_path, h, 0U, &slot) &&
                      slot.l2_raw == 1U,
                  "qcow2 overlay discard of unallocated cluster becomes zero-plain");
            check(open_default(child_path, IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                      byteio_read_at(&io.io, 0U, readback.data(), 16U) == BYTEIO_STATUS_OK &&
                      std::all_of(readback.begin(), readback.begin() + 16,
                                  [](std::uint8_t v) { return v == 0U; }),
                  "qcow2 overlay discarded unallocated cluster masks parent");
            close_if_open(&io);
            check(read_whole_file(raw_path) == changed_snapshot,
                  "qcow2 overlay discard leaves changed raw parent unchanged");
        }
    }

    /* Multi-level QCOW2 backing chain. */
    {
        TempDir dir("qcow2-backing-chain");
        const std::string base_path = (dir.path() / "base.qcow2").string();
        const std::string ov1_path = (dir.path() / "ov1.qcow2").string();
        const std::string ov2_path = (dir.path() / "ov2.qcow2").string();
        const std::uint64_t size = 6U * cluster;
        std::vector<std::uint8_t> readback(static_cast<std::size_t>(cluster), 0U);
        img_instance io{};

        check(create_image(base_path, size, static_cast<std::uint32_t>(cluster),
                           IMG_OPEN_FLAG_MUST_CREATE, &io) == IMG_STATUS_OK,
              "qcow2 creates multi-level chain base");
        for (std::uint64_t index = 0U; index < 6U; ++index) {
            std::vector<std::uint8_t> pattern(static_cast<std::size_t>(cluster),
                                              static_cast<std::uint8_t>(0xa0U + index));

            check(byteio_write_at(&io.io, index * cluster, pattern.data(), pattern.size()) == BYTEIO_STATUS_OK,
                  "qcow2 writes base chain cluster " + std::to_string(index));
        }
        img_instance_close(&io);
        const std::vector<std::uint8_t> base_snapshot = read_whole_file(base_path);

        check(create_overlay(ov1_path, size, static_cast<std::uint32_t>(cluster),
                             "base.qcow2", "qcow2", "", IMG_OPEN_FLAG_MUST_CREATE, &io) ==
                  IMG_STATUS_OK,
              "qcow2 creates first qcow2 overlay");
        check(byteio_read_at(&io.io, 0U, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  readback[0] == 0xa0U,
              "qcow2 first overlay reads base");
        {
            std::vector<std::uint8_t> pattern(static_cast<std::size_t>(cluster), 0xb1U);

            check(byteio_write_at(&io.io, cluster, pattern.data(), pattern.size()) == BYTEIO_STATUS_OK,
                  "qcow2 first overlay writes full cluster");
        }
        {
            const std::uint8_t bytes[4] = { 0xc2U, 0xc2U, 0xc2U, 0xc2U };

            check(byteio_write_at(&io.io, 2U * cluster + 100U, bytes, sizeof(bytes)) == BYTEIO_STATUS_OK,
                  "qcow2 first overlay partial write copies base");
        }
        check(byteio_fill_range(&io.io, 3U * cluster, cluster, 0U) == BYTEIO_STATUS_OK,
              "qcow2 first overlay full zero masks base");
        img_instance_close(&io);
        check(probe_image(ov1_path) == IMG_STATUS_OK, "qcow2 first overlay validates");
        const std::vector<std::uint8_t> ov1_snapshot = read_whole_file(ov1_path);
        check(read_whole_file(base_path) == base_snapshot,
              "qcow2 first overlay writes leave base unchanged");

        check(create_overlay(ov2_path, size, static_cast<std::uint32_t>(cluster),
                             "ov1.qcow2", "qcow2", "", IMG_OPEN_FLAG_MUST_CREATE, &io) ==
                  IMG_STATUS_OK,
              "qcow2 creates second qcow2 overlay");
        check(byteio_read_at(&io.io, 0U, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  readback[0] == 0xa0U,
              "qcow2 second overlay falls back to base through first overlay");
        check(byteio_read_at(&io.io, cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  readback[0] == 0xb1U,
              "qcow2 second overlay reads first overlay data");
        check(byteio_read_at(&io.io, 2U * cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  readback[99] == 0xa2U && readback[100] == 0xc2U && readback[104] == 0xa2U,
              "qcow2 second overlay reads first overlay COW cluster");
        check(byteio_read_at(&io.io, 3U * cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  std::all_of(readback.begin(), readback.end(),
                              [](std::uint8_t v) { return v == 0U; }),
              "qcow2 first overlay zero-plain masks base through second overlay");
        check(byteio_read_at(&io.io, 4U * cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  readback[0] == 0xa4U,
              "qcow2 second overlay reads untouched base cluster");
        {
            const std::uint8_t bytes[4] = { 0xd4U, 0xd4U, 0xd4U, 0xd4U };

            check(byteio_write_at(&io.io, 4U * cluster + 50U, bytes, sizeof(bytes)) == BYTEIO_STATUS_OK,
                  "qcow2 second overlay partial write copies multi-level backing");
        }
        {
            std::vector<std::uint8_t> pattern(static_cast<std::size_t>(cluster), 0xe5U);

            check(byteio_write_at(&io.io, 5U * cluster, pattern.data(), pattern.size()) == BYTEIO_STATUS_OK,
                  "qcow2 second overlay writes full cluster");
        }
        img_instance_close(&io);
        check(read_whole_file(base_path) == base_snapshot,
              "qcow2 second overlay writes leave base unchanged");
        check(read_whole_file(ov1_path) == ov1_snapshot,
              "qcow2 second overlay writes leave first overlay unchanged");
        check(probe_image(ov2_path) == IMG_STATUS_OK, "qcow2 second overlay validates");
        check(open_default(ov2_path, IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  byteio_read_at(&io.io, 4U * cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  readback[49] == 0xa4U && readback[50] == 0xd4U && readback[54] == 0xa4U,
              "qcow2 second overlay COW cluster persists");
        close_if_open(&io);

        /* Parent data changes are visible through unallocated overlay regions. */
        check(open_default(base_path, IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  byteio_fill_range(&io.io, 0U, cluster, 0x99U) == BYTEIO_STATUS_OK,
              "qcow2 updates base data cluster");
        close_if_open(&io);
        check(probe_image(base_path) == IMG_STATUS_OK, "qcow2 updated base still validates");
        check(open_default(ov2_path, IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  byteio_read_at(&io.io, 0U, readback.data(), 32U) == BYTEIO_STATUS_OK &&
                  readback[0] == 0x99U && readback[31] == 0x99U &&
                  byteio_read_at(&io.io, 4U * cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  readback[50] == 0xd4U,
              "qcow2 overlay observes changed base data but preserves own COW cluster");
        close_if_open(&io);
    }

    /* Shared L2 table and shared data cluster COW on a backed overlay. */
    {
        TempDir dir("qcow2-backing-shared");
        const std::uint64_t small_cluster = 512U;
        const std::uint64_t l2_coverage = small_cluster * (small_cluster / 8U);
        const std::uint64_t size = 2U * l2_coverage;
        const std::string raw_path = (dir.path() / "base.raw").string();
        const std::string child_path = (dir.path() / "shared.qcow2").string();
        RawHeader h{};
        L2Slot slot{};
        img_instance io{};
        std::vector<std::uint8_t> readback(static_cast<std::size_t>(small_cluster), 0U);

        check(write_whole_file(raw_path, std::vector<std::uint8_t>(
                                             static_cast<std::size_t>(size), 0x7aU)),
              "qcow2 writes shared COW raw parent");
        const std::vector<std::uint8_t> raw_snapshot = read_whole_file(raw_path);
        check(create_overlay(child_path, size, static_cast<std::uint32_t>(small_cluster),
                             "base.raw", "raw", "", IMG_OPEN_FLAG_MUST_CREATE, &io) ==
                  IMG_STATUS_OK,
              "qcow2 creates small-cluster overlay for shared COW");
        {
            std::vector<std::uint8_t> pattern(static_cast<std::size_t>(small_cluster), 0x33U);

            check(byteio_write_at(&io.io, 0U, pattern.data(), pattern.size()) == BYTEIO_STATUS_OK,
                  "qcow2 writes initial overlay cluster for shared COW");
        }
        img_instance_close(&io);
        check(read_raw_header(child_path, &h) && read_l2_slot(child_path, h, 0U, &slot),
              "qcow2 reads shared COW overlay slot");
        const std::uint64_t old_l2_offset = slot.l2_offset;
        const std::uint64_t data0 = slot.l2_raw & kL2OffsetMask;

        check(set_l1(child_path, h, 1U, slot.l1_raw) &&
                  set_refcount(child_path, h, old_l2_offset / small_cluster, 2U),
              "qcow2 shares L2 table on backed overlay");
        check(probe_image(child_path) == IMG_STATUS_OK,
              "qcow2 shared L2 backed overlay validates");
        check(open_default(child_path, IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  byteio_read_at(&io.io, l2_coverage, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  readback[0] == 0x33U,
              "qcow2 shared L2 backed overlay reads shared data");
        {
            const std::uint8_t bytes[4] = { 0x88U, 0x88U, 0x88U, 0x88U };

            check(byteio_write_at(&io.io, l2_coverage + 100U, bytes, sizeof(bytes)) == BYTEIO_STATUS_OK,
                  "qcow2 writes through shared L2 on backed overlay");
        }
        img_instance_close(&io);
        check(probe_image(child_path) == IMG_STATUS_OK,
              "qcow2 shared L2 backed COW overlay validates");
        check(open_default(child_path, IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  byteio_read_at(&io.io, 0U, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  readback[0] == 0x33U &&
                  byteio_read_at(&io.io, l2_coverage, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  readback[99] == 0x33U && readback[100] == 0x88U && readback[104] == 0x33U,
              "qcow2 shared L2 backed COW preserves first mapping and updates second");
        close_if_open(&io);
        check(read_whole_file(raw_path) == raw_snapshot,
              "qcow2 shared L2 backed COW leaves raw parent unchanged");
        (void)data0;
    }
}

void test_backing_chain_cycles_and_depth()
{
    TempDir dir("qcow2-backing-cycles");
    const std::string template_path = (dir.path() / "template.qcow2").string();
    img_instance io{};

    check(create_image(template_path, 8U * 4096U, 4096U, IMG_OPEN_FLAG_MUST_CREATE, &io) ==
              IMG_STATUS_OK,
          "qcow2 creates cycle test template");
    img_instance_close(&io);
    const std::vector<std::uint8_t> qcow2_format = bytes_of("qcow2");

    /* Self reference. */
    {
        const std::string self_path = (dir.path() / "self.qcow2").string();

        check(craft_overlay(template_path, self_path, bytes_of("self.qcow2"), &qcow2_format, 1, false),
              "qcow2 crafts self-referencing overlay");
        check(probe_image(self_path) == IMG_STATUS_UNSUPPORTED,
              "qcow2 rejects self-referencing backing chain");
    }
    /* Two-file cycle. */
    {
        const std::string a_path = (dir.path() / "cycle-a.qcow2").string();
        const std::string b_path = (dir.path() / "cycle-b.qcow2").string();

        check(craft_overlay(template_path, a_path, bytes_of("cycle-b.qcow2"), &qcow2_format, 1, false) &&
                  craft_overlay(template_path, b_path, bytes_of("cycle-a.qcow2"), &qcow2_format, 1, false),
              "qcow2 crafts two-file backing cycle");
        check(probe_image(a_path) == IMG_STATUS_UNSUPPORTED,
              "qcow2 rejects two-file backing cycle");
    }
    /* Depth limit: 16 images total allowed, 17th rejected and cleaned up. */
    {
        const std::uint64_t size = 4U * 4096U;
        std::string previous_path = (dir.path() / "img1.qcow2").string();
        std::vector<std::uint8_t> readback(4096U, 0U);

        check(create_image(previous_path, size, 4096U, IMG_OPEN_FLAG_MUST_CREATE, &io) ==
                  IMG_STATUS_OK,
              "qcow2 creates depth chain base");
        {
            std::vector<std::uint8_t> pattern(4096U, 0x6aU);

            check(byteio_write_at(&io.io, 0U, pattern.data(), pattern.size()) == BYTEIO_STATUS_OK,
                  "qcow2 writes depth chain base pattern");
        }
        img_instance_close(&io);
        bool chain_ok = true;

        for (int level = 2; level <= 16; ++level) {
            const std::string path =
                (dir.path() / ("img" + std::to_string(level) + ".qcow2")).string();
            const std::string previous_name =
                std::filesystem::path(previous_path).filename().string();
            const img_status status = create_overlay(
                path,
                size,
                4096U,
                previous_name,
                "qcow2",
                "",
                IMG_OPEN_FLAG_MUST_CREATE,
                &io);

            if (status != IMG_STATUS_OK) {
                chain_ok = false;
                check(false, "qcow2 creates depth chain level " + std::to_string(level));
                break;
            }
            img_instance_close(&io);
            previous_path = path;
        }
        check(chain_ok, "qcow2 creates 16-image backing chain");
        if (chain_ok) {
            check(probe_image(previous_path) == IMG_STATUS_OK, "qcow2 16-image chain opens");
            check(open_default(previous_path, IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                      byteio_read_at(&io.io, 0U, readback.data(), 16U) == BYTEIO_STATUS_OK &&
                      std::all_of(readback.begin(), readback.begin() + 16,
                                  [](std::uint8_t v) { return v == 0x6aU; }),
                  "qcow2 16-image chain reads base fallback");
            close_if_open(&io);
            const std::string too_deep = (dir.path() / "img17.qcow2").string();
            const std::string previous_name =
                std::filesystem::path(previous_path).filename().string();

            check(create_overlay(
                      too_deep,
                      size,
                      4096U,
                      previous_name,
                      "qcow2",
                      "",
                      IMG_OPEN_FLAG_MUST_CREATE,
                      &io) == IMG_STATUS_UNSUPPORTED,
                  "qcow2 rejects 17-image backing chain by depth limit");
            check(!std::filesystem::exists(too_deep),
                  "qcow2 depth failure leaves no overlay file");
        }
        check(probe_image(previous_path) == IMG_STATUS_OK,
              "qcow2 depth failure leaves parent chain unchanged");
    }
}

void test_overlay_creation_and_cleanup()
{
    TempDir dir("qcow2-overlay-create");
    const std::string raw_path = (dir.path() / "base.raw").string();
    const std::string other_raw = (dir.path() / "other.raw").string();
    const std::string qcow_path = (dir.path() / "base.qcow2").string();
    const std::uint64_t cluster = 4096U;
    const std::uint64_t size = 4U * cluster;
    img_instance io{};

    check(write_whole_file(raw_path, std::vector<std::uint8_t>(size, 0x55U)),
          "qcow2 writes creation raw parent");
    check(write_whole_file(other_raw, std::vector<std::uint8_t>(size, 0x66U)),
          "qcow2 writes mismatched raw parent");
    check(create_image(qcow_path, size, static_cast<std::uint32_t>(cluster),
                       IMG_OPEN_FLAG_MUST_CREATE, &io) == IMG_STATUS_OK,
          "qcow2 creates creation qcow2 parent");
    img_instance_close(&io);
    const std::vector<std::uint8_t> raw_snapshot = read_whole_file(raw_path);
    const std::vector<std::uint8_t> qcow_snapshot = read_whole_file(qcow_path);

    {
        const std::string overlay = (dir.path() / "ok-raw.qcow2").string();

        check(create_overlay(overlay, size, static_cast<std::uint32_t>(cluster),
                             "base.raw", "raw", raw_path, IMG_OPEN_FLAG_MUST_CREATE, &io) ==
                  IMG_STATUS_OK,
              "qcow2 creates overlay with trusted backing path");
        img_instance_close(&io);
        check(probe_image(overlay) == IMG_STATUS_OK, "qcow2 created overlay reopens");
        check(open_default(overlay, IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  io.io.size_bytes == size,
              "qcow2 reopens created overlay with logical size");
        {
            std::uint8_t readback[8];

            check(byteio_read_at(&io.io, 0U, readback, sizeof(readback)) == BYTEIO_STATUS_OK &&
                      readback[0] == 0x55U,
                  "qcow2 created overlay reads parent data");
        }
        close_if_open(&io);
        check(read_whole_file(raw_path) == raw_snapshot,
              "qcow2 overlay creation leaves raw parent unchanged");
    }
    {
        const std::string overlay = (dir.path() / "path-only.qcow2").string();

        check(create_overlay(overlay, size, static_cast<std::uint32_t>(cluster),
                             "", "raw", raw_path, IMG_OPEN_FLAG_MUST_CREATE, &io) ==
                  IMG_STATUS_OK,
              "qcow2 derives stored backing name from trusted path");
        img_instance_close(&io);
        RawHeader h{};

        check(read_raw_header(overlay, &h) && h.backing_size == 8U,
              "qcow2 derived backing name length");
        check(std::memcmp(read_whole_file(overlay).data() + h.backing_offset, "base.raw", 8U) == 0,
              "qcow2 derived stored backing name is basename");
        check(probe_image(overlay) == IMG_STATUS_OK, "qcow2 path-only overlay reopens");
    }
    {
        const std::string overlay = (dir.path() / "ok-qcow2.qcow2").string();

        check(create_overlay(overlay, size, static_cast<std::uint32_t>(cluster),
                             "base.qcow2", "qcow2", "", IMG_OPEN_FLAG_MUST_CREATE, &io) ==
                  IMG_STATUS_OK,
              "qcow2 creates qcow2-backed overlay");
        img_instance_close(&io);
        check(probe_image(overlay) == IMG_STATUS_OK, "qcow2 qcow2-backed overlay reopens");
        check(read_whole_file(qcow_path) == qcow_snapshot,
              "qcow2 qcow2 overlay creation leaves parent unchanged");
    }
    {
        const std::string overlay = (dir.path() / "bad-path.qcow2").string();

        check(create_overlay(overlay, size, static_cast<std::uint32_t>(cluster),
                             "../base.raw", "raw", "", IMG_OPEN_FLAG_MUST_CREATE, &io) ==
                  IMG_STATUS_UNSUPPORTED,
              "qcow2 overlay creation rejects traversal backing name");
        check(!std::filesystem::exists(overlay), "qcow2 traversal rejection leaves no file");
    }
    {
        const std::string overlay = (dir.path() / "bad-format.qcow2").string();

        check(create_overlay(overlay, size, static_cast<std::uint32_t>(cluster),
                             "base.raw", "vmdk", "", IMG_OPEN_FLAG_MUST_CREATE, &io) ==
                  IMG_STATUS_UNSUPPORTED,
              "qcow2 overlay creation rejects unknown backing format");
        check(!std::filesystem::exists(overlay), "qcow2 unknown format leaves no file");
    }
    {
        const std::string overlay = (dir.path() / "missing-format.qcow2").string();

        check(create_overlay(overlay, size, static_cast<std::uint32_t>(cluster),
                             "base.raw", "", "", IMG_OPEN_FLAG_MUST_CREATE, &io) ==
                  IMG_STATUS_INVALID_ARGUMENT,
              "qcow2 overlay creation requires backing format");
        check(!std::filesystem::exists(overlay), "qcow2 missing format leaves no file");
    }
    {
        const std::string overlay = (dir.path() / "empty-format.qcow2").string();
        open_options options{};

        options.struct_size = static_cast<std::uint32_t>(sizeof(open_options));
        options.cluster_size = static_cast<std::uint32_t>(cluster);
        options.backing_file = "base.raw";
        options.backing_format = "";
        check(open_with_options(
                  overlay.c_str(),
                  IMG_OPEN_FLAG_MUST_CREATE,
                  512U,
                  size,
                  &options,
                  &io) == IMG_STATUS_INVALID_ARGUMENT,
              "qcow2 overlay creation rejects empty backing format string");
        check(!std::filesystem::exists(overlay), "qcow2 empty format leaves no file");
    }
    {
        const std::string overlay = (dir.path() / "missing-parent.qcow2").string();

        check(create_overlay(overlay, size, static_cast<std::uint32_t>(cluster),
                             "missing.raw", "raw", "", IMG_OPEN_FLAG_MUST_CREATE, &io) ==
                  IMG_STATUS_NOT_FOUND,
              "qcow2 overlay creation reports missing raw parent");
        check(!std::filesystem::exists(overlay), "qcow2 missing parent leaves no overlay file");
        check(create_overlay(overlay, size, static_cast<std::uint32_t>(cluster),
                             "missing.qcow2", "qcow2", "", IMG_OPEN_FLAG_MUST_CREATE, &io) ==
                  IMG_STATUS_NOT_FOUND,
              "qcow2 overlay creation reports missing qcow2 parent");
        check(!std::filesystem::exists(overlay), "qcow2 missing qcow2 parent leaves no file");
    }
    {
        const std::string corrupt = (dir.path() / "corrupt.qcow2").string();
        const std::string overlay = (dir.path() / "corrupt-parent.qcow2").string();

        check(write_whole_file(corrupt, bytes_of("not a qcow2 file")),
              "qcow2 writes corrupt qcow2 parent");
        check(create_overlay(overlay, size, static_cast<std::uint32_t>(cluster),
                             "corrupt.qcow2", "qcow2", "", IMG_OPEN_FLAG_MUST_CREATE, &io) ==
                  IMG_STATUS_LAYOUT_ERROR,
              "qcow2 overlay creation rejects corrupt qcow2 parent");
        check(!std::filesystem::exists(overlay), "qcow2 corrupt parent leaves no overlay file");
    }
    {
        const std::string dirty = (dir.path() / "dirty.qcow2").string();
        const std::string overlay = (dir.path() / "dirty-parent.qcow2").string();

        check(copy_file_to(qcow_path, dirty) && patch_u64(dirty, 72U, 1ULL),
              "qcow2 creates dirty qcow2 parent");
        check(create_overlay(overlay, size, static_cast<std::uint32_t>(cluster),
                             "dirty.qcow2", "qcow2", "", IMG_OPEN_FLAG_MUST_CREATE, &io) ==
                  IMG_STATUS_UNSUPPORTED,
              "qcow2 overlay creation rejects unsupported parent feature");
        check(!std::filesystem::exists(overlay), "qcow2 unsupported parent leaves no file");
    }
    {
        const std::string overlay = (dir.path() / "mismatch.qcow2").string();

        check(create_overlay(overlay, size, static_cast<std::uint32_t>(cluster),
                             "base.raw", "raw", other_raw, IMG_OPEN_FLAG_MUST_CREATE, &io) ==
                  IMG_STATUS_UNSUPPORTED,
              "qcow2 overlay creation rejects mismatched trusted path");
        check(!std::filesystem::exists(overlay), "qcow2 trusted path mismatch leaves no file");
        check(create_overlay(overlay, size, static_cast<std::uint32_t>(cluster),
                             "base.raw", "raw", (dir.path() / "missing-trusted.raw").string(),
                             IMG_OPEN_FLAG_MUST_CREATE, &io) == IMG_STATUS_NOT_FOUND,
              "qcow2 overlay creation reports missing trusted path");
        check(!std::filesystem::exists(overlay), "qcow2 missing trusted path leaves no file");
    }
    {
        const std::string existing = (dir.path() / "existing-empty.qcow2").string();
        const std::string existing_content = (dir.path() / "existing-content.qcow2").string();

        check(write_whole_file(existing, {}), "qcow2 creates preexisting empty target");
        check(create_overlay(existing, size, static_cast<std::uint32_t>(cluster),
                             "missing.raw", "raw", "", IMG_OPEN_FLAG_ALLOW_CREATE, &io) ==
                  IMG_STATUS_NOT_FOUND,
              "qcow2 ALLOW_CREATE failure reports parent error");
        check(std::filesystem::exists(existing) && file_size_of(existing) == 0U,
              "qcow2 failed ALLOW_CREATE restores preexisting empty target to zero bytes");
        check(write_whole_file(existing_content, bytes_of("keep")),
              "qcow2 creates preexisting target content");
        check(create_overlay(existing_content, size, static_cast<std::uint32_t>(cluster),
                             "missing.raw", "raw", "", IMG_OPEN_FLAG_MUST_CREATE, &io) ==
                  IMG_STATUS_ALREADY_EXISTS,
              "qcow2 MUST_CREATE with backing rejects existing target");
        check(read_text_file(existing_content) == "keep",
              "qcow2 MUST_CREATE with backing preserves existing target");
    }
    {
        const std::string overlay = (dir.path() / "long-name.qcow2").string();
        const std::string long_name = std::string(200U, 'a') + "/" + std::string(200U, 'b');

        check(create_overlay(overlay, 4U * 512U, 512U, long_name, "raw", "",
                             IMG_OPEN_FLAG_MUST_CREATE, &io) == IMG_STATUS_INVALID_ARGUMENT,
              "qcow2 overlay creation rejects name that does not fit header cluster");
        check(!std::filesystem::exists(overlay), "qcow2 long name leaves no file");
        const std::string too_long(1024U, 'a');

        check(create_overlay(overlay, size, static_cast<std::uint32_t>(cluster),
                             too_long, "raw", "", IMG_OPEN_FLAG_MUST_CREATE, &io) ==
                  IMG_STATUS_UNSUPPORTED,
              "qcow2 overlay creation rejects backing name over 1023 bytes");
        check(!std::filesystem::exists(overlay), "qcow2 oversized name leaves no file");
    }
    {
        const std::string overlay = (dir.path() / "qemu-style-write.qcow2").string();
        const std::string qemu_template = (dir.path() / "qemu-template.qcow2").string();
        const std::vector<std::uint8_t> raw_format = bytes_of("raw");
        std::vector<std::uint8_t> readback(static_cast<std::size_t>(cluster), 0U);

        check(create_image(qemu_template, size, static_cast<std::uint32_t>(cluster),
                           IMG_OPEN_FLAG_MUST_CREATE, &io) == IMG_STATUS_OK,
              "qcow2 creates QEMU-style overlay template");
        img_instance_close(&io);
        check(craft_overlay(qemu_template, overlay, bytes_of("base.raw"), &raw_format, 1, true),
              "qcow2 crafts QEMU-style overlay with feature table");
        check(probe_image(overlay) == IMG_STATUS_OK, "qcow2 QEMU-style overlay opens");
        check(open_default(overlay, IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK,
              "qcow2 opens QEMU-style overlay");
        {
            const std::uint8_t bytes[4] = { 3U, 2U, 1U, 0U };

            check(byteio_read_at(&io.io, 0U, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                      readback[0] == 0x55U &&
                      byteio_write_at(&io.io, cluster + 40U, bytes, sizeof(bytes)) == BYTEIO_STATUS_OK,
                  "qcow2 QEMU-style overlay read and partial COW write");
        }
        img_instance_close(&io);
        check(probe_image(overlay) == IMG_STATUS_OK, "qcow2 QEMU-style overlay validates after write");
        check(open_default(overlay, IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK &&
                  byteio_read_at(&io.io, cluster, readback.data(), readback.size()) == BYTEIO_STATUS_OK &&
                  readback[39] == 0x55U && readback[40] == 3U && readback[44] == 0x55U,
              "qcow2 QEMU-style overlay COW write persists");
        close_if_open(&io);
    }
    check(read_whole_file(raw_path) == raw_snapshot,
          "qcow2 overlay creation suite leaves base raw unchanged");
    check(read_whole_file(qcow_path) == qcow_snapshot,
          "qcow2 overlay creation suite leaves base qcow2 unchanged");
}

void test_safe_repair_leaks()
{
    TempDir dir("qcow2-safe-repair");
    const std::string base = (dir.path() / "base.qcow2").string();
    const std::string over = (dir.path() / "over.qcow2").string();
    const std::string leak = (dir.path() / "leak.qcow2").string();
    const std::string under = (dir.path() / "under.qcow2").string();
    const std::string mixed = (dir.path() / "mixed.qcow2").string();
    const std::string ro_leak = (dir.path() / "ro-leak.qcow2").string();
    img_instance io{};
    RawHeader h{};
    std::uint64_t l1_raw = 0U;
    std::uint64_t l2_offset = 0U;
    std::uint64_t l2_raw = 0U;
    std::uint64_t data_cluster = 0U;

    check(create_image(base, kDiskSize, 0U, IMG_OPEN_FLAG_MUST_CREATE, &io) == IMG_STATUS_OK,
          "qcow2 repair base created");
    {
        std::vector<std::uint8_t> data(16U * 1024U, 0x5aU);

        check(byteio_write_at(&io.io, 0U, data.data(), data.size()) == BYTEIO_STATUS_OK &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
              "qcow2 repair base seeded");
    }
    img_instance_close(&io);
    check(read_raw_header(base, &h), "qcow2 repair reads header");
    check(get_l1(base, h, 0U, &l1_raw) && (l1_raw & kL2OffsetMask) != 0U,
          "qcow2 repair reads L1 entry");
    l2_offset = l1_raw & kL2OffsetMask;
    check(get_l2(base, l2_offset, 0U, &l2_raw) && (l2_raw & kL2OffsetMask) != 0U,
          "qcow2 repair reads L2 entry");
    data_cluster = (l2_raw & kL2OffsetMask) / h.cluster_size();

    check(copy_file_to(base, over), "qcow2 repair copies base for over-count");
    check(set_refcount(over, h, data_cluster, 2U), "qcow2 repair over-counts data cluster");
    check(probe_image(over) == IMG_STATUS_LAYOUT_ERROR,
          "qcow2 over-count rejected without SAFE_REPAIR");
    check(open_default(over, IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR, &io) == IMG_STATUS_OK,
          "qcow2 SAFE_REPAIR repairs over-counted data cluster");
    {
        std::uint8_t byte = 0U;

        check(byteio_read_at(&io.io, 0U, &byte, 1U) == BYTEIO_STATUS_OK && byte == 0x5aU,
              "qcow2 repaired over-count keeps data");
    }
    img_instance_close(&io);
    {
        std::uint16_t ref = 0U;

        check(get_refcount(over, h, data_cluster, &ref) && ref == 1U,
              "qcow2 over-count lowered to one");
    }
    check(probe_image(over) == IMG_STATUS_OK, "qcow2 repaired over-count reopens");

    check(copy_file_to(base, leak), "qcow2 repair copies base for leak");
    check(set_refcount(leak, h, 20U, 1U), "qcow2 repair marks free cluster leaked");
    check(probe_image(leak) == IMG_STATUS_LAYOUT_ERROR,
          "qcow2 leak rejected without SAFE_REPAIR");
    check(open_default(leak, IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR, &io) == IMG_STATUS_OK,
          "qcow2 SAFE_REPAIR repairs leaked cluster");
    img_instance_close(&io);
    {
        std::uint16_t ref = 1U;

        check(get_refcount(leak, h, 20U, &ref) && ref == 0U,
              "qcow2 leaked cluster refcount cleared");
    }
    check(probe_image(leak) == IMG_STATUS_OK, "qcow2 repaired leak reopens");

    check(copy_file_to(base, under), "qcow2 repair copies base for under-count");
    check(set_refcount(under, h, data_cluster, 0U), "qcow2 repair clears data cluster refcount");
    {
        const std::vector<std::uint8_t> before = read_whole_file(under);

        check(open_default(under, IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR, &io) ==
                  IMG_STATUS_LAYOUT_ERROR,
              "qcow2 SAFE_REPAIR rejects under-count");
        check(read_whole_file(under) == before, "qcow2 rejected under-count image unchanged");
    }

    check(copy_file_to(base, mixed), "qcow2 repair copies base for mixed damage");
    check(set_refcount(mixed, h, 20U, 1U), "qcow2 mixed image has leak");
    check(set_l2(mixed, l2_offset, 0U, h.rt_offset | (1ULL << 63)),
          "qcow2 mixed image has structural overlap");
    {
        const std::vector<std::uint8_t> before = read_whole_file(mixed);

        check(open_default(mixed, IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR, &io) ==
                  IMG_STATUS_LAYOUT_ERROR,
              "qcow2 SAFE_REPAIR rejects structural damage with leak");
        check(read_whole_file(mixed) == before,
              "qcow2 structural failure leaves leak unrepaired (no partial write)");
    }

    check(copy_file_to(base, ro_leak), "qcow2 repair copies base for read-only leak");
    check(set_refcount(ro_leak, h, 20U, 1U), "qcow2 read-only image has leak");
    {
        const std::vector<std::uint8_t> before = read_whole_file(ro_leak);

        check(open_default(ro_leak,
                           IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY |
                               IMG_OPEN_FLAG_SAFE_REPAIR,
                           &io) == IMG_STATUS_UNSUPPORTED,
              "qcow2 read-only SAFE_REPAIR rejects repairable leak");
        check(read_whole_file(ro_leak) == before, "qcow2 read-only SAFE_REPAIR leaves file unchanged");
    }
    check(open_default(base,
                       IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY |
                           IMG_OPEN_FLAG_SAFE_REPAIR,
                       &io) == IMG_STATUS_OK,
          "qcow2 read-only SAFE_REPAIR accepts valid image");
    img_instance_close(&io);

    {
        TempFile created("qcow2-repair-create", ".qcow2");

        check(open_default(created.text(),
                           IMG_OPEN_FLAG_MUST_CREATE | IMG_OPEN_FLAG_SAFE_REPAIR,
                           &io) == IMG_STATUS_UNSUPPORTED,
              "qcow2 MUST_CREATE with SAFE_REPAIR rejected");
        check(!std::filesystem::exists(created.path()), "qcow2 rejected SAFE_REPAIR create leaves no file");
    }

    {
        const std::string overlay = (dir.path() / "overlay.qcow2").string();
        const std::vector<std::uint8_t> base_snapshot = read_whole_file(base);

        check(create_overlay(overlay, kDiskSize, 0U, "base.qcow2", "qcow2", base, IMG_OPEN_FLAG_MUST_CREATE, &io) ==
                  IMG_STATUS_OK,
              "qcow2 repair creates overlay over base");
        img_instance_close(&io);
        check(set_refcount(base, h, 20U, 1U), "qcow2 repair leaks parent cluster");
        check(open_default(overlay,
                           IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                           &io) == IMG_STATUS_LAYOUT_ERROR,
              "qcow2 SAFE_REPAIR does not repair backing parent leak");
        {
            std::uint16_t ref = 0U;

            check(get_refcount(base, h, 20U, &ref) && ref == 1U,
                  "qcow2 leaked parent cluster left untouched");
        }
        {
            std::vector<std::uint8_t> restored = base_snapshot;
            std::ofstream out(base, std::ios::binary | std::ios::trunc);

            out.write(reinterpret_cast<const char*>(restored.data()),
                      static_cast<std::streamsize>(restored.size()));
        }
    }

    {
        const std::string chain_base = (dir.path() / "chain-base.qcow2").string();
        const std::string chain_overlay = (dir.path() / "chain-overlay.qcow2").string();
        const std::string hidden_base = chain_base + ".hidden";
        RawHeader overlay_header{};

        check(create_image(chain_base, kDiskSize, 0U, IMG_OPEN_FLAG_MUST_CREATE, &io) == IMG_STATUS_OK,
              "qcow2 repair creates backing base");
        img_instance_close(&io);
        check(create_overlay(chain_overlay, kDiskSize, 0U, "chain-base.qcow2", "qcow2", chain_base,
                             IMG_OPEN_FLAG_MUST_CREATE, &io) == IMG_STATUS_OK,
              "qcow2 repair creates overlay over backing base");
        img_instance_close(&io);
        check(read_raw_header(chain_overlay, &overlay_header), "qcow2 repair reads overlay header");
        check(set_refcount(chain_overlay, overlay_header, 20U, 1U),
              "qcow2 repair leaks overlay cluster");
        const std::vector<std::uint8_t> overlay_before = read_whole_file(chain_overlay);
        std::error_code rename_error;
        std::filesystem::rename(chain_base, hidden_base, rename_error);
        check(!rename_error, "qcow2 repair hides backing parent");
        check(open_default(chain_overlay,
                           IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                           &io) == IMG_STATUS_NOT_FOUND,
              "qcow2 SAFE_REPAIR missing backing fails after deferred top repair");
        check(read_whole_file(chain_overlay) == overlay_before,
              "qcow2 failed chain repair leaves overlay leak unrepaired");
        rename_error.clear();
        std::filesystem::rename(hidden_base, chain_base, rename_error);
        check(!rename_error, "qcow2 repair restores backing parent");
    }
}

void test_plugin_result_matrix()
{
    TempDir dir("qcow2-result-matrix");
    const std::string clean = (dir.path() / "clean.qcow2").string();
    const std::string missing = (dir.path() / "missing.qcow2").string();
    const std::string leak = (dir.path() / "leak.qcow2").string();
    const std::string under = (dir.path() / "under.qcow2").string();
    img_instance io{};
    img_open_result result{};
    RawHeader h{};

    check(
        open_plugin_result(clean, IMG_OPEN_FLAG_MUST_CREATE, kDiskSize, &io, &result) ==
                IMG_STATUS_OK &&
            result.image_state == IMG_IMAGE_STATE_CLEAN,
        "qcow2 plugin create reports clean");
    {
        std::vector<std::uint8_t> data(16U * 1024U, 0x5aU);

        check(byteio_write_at(&io.io, 0U, data.data(), data.size()) == BYTEIO_STATUS_OK &&
                  byteio_flush(&io.io) == BYTEIO_STATUS_OK,
              "qcow2 plugin matrix seeds data");
    }
    img_instance_close(&io);
    check(
        open_plugin_result(clean, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io, &result) ==
                IMG_STATUS_OK &&
            result.image_state == IMG_IMAGE_STATE_CLEAN,
        "qcow2 plugin clean open reports clean");
    img_instance_close(&io);
    check(
        open_plugin_result(
            clean,
            IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
            0U,
            &io,
            &result) == IMG_STATUS_OK &&
            result.image_state == IMG_IMAGE_STATE_CLEAN,
        "qcow2 plugin writable SAFE_REPAIR on clean image reports clean");
    img_instance_close(&io);
    check(
        open_plugin_result(
            clean,
            IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY |
                IMG_OPEN_FLAG_SAFE_REPAIR,
            0U,
            &io,
            &result) == IMG_STATUS_OK &&
            result.image_state == IMG_IMAGE_STATE_CLEAN,
        "qcow2 plugin read-only SAFE_REPAIR on clean image reports clean");
    check(byteio_write_at(&io.io, 0U, "x", 1U) == BYTEIO_STATUS_READ_ONLY,
        "qcow2 plugin read-only SAFE_REPAIR still rejects writes");
    img_instance_close(&io);
    check(
        open_plugin_result(
            missing,
            IMG_OPEN_FLAG_MUST_CREATE | IMG_OPEN_FLAG_SAFE_REPAIR,
            kDiskSize,
            &io,
            &result) == IMG_STATUS_UNSUPPORTED &&
            result.image_state == IMG_IMAGE_STATE_UNKNOWN,
        "qcow2 plugin MUST_CREATE with SAFE_REPAIR returns unsupported");
    check(!std::filesystem::exists(missing),
        "qcow2 plugin MUST_CREATE with SAFE_REPAIR creates no file");
    check(
        open_plugin_result(missing, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io, &result) ==
                IMG_STATUS_NOT_FOUND &&
            result.image_state == IMG_IMAGE_STATE_UNKNOWN,
        "qcow2 plugin missing file reports unknown");

    check(read_raw_header(clean, &h), "qcow2 matrix reads header");
    check(copy_file_to(clean, leak) && set_refcount(leak, h, 20U, 1U),
        "qcow2 matrix creates leaked cluster image");
    {
        const std::vector<std::uint8_t> before = read_whole_file(leak);

        check(
            open_plugin_result(leak, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io, &result) ==
                    IMG_STATUS_LAYOUT_ERROR &&
                result.image_state == IMG_IMAGE_STATE_REPAIRABLE,
            "qcow2 plugin leak reports repairable without SAFE_REPAIR");
        check(read_whole_file(leak) == before,
            "qcow2 plugin leak plain open leaves file unchanged");
        check(
            open_plugin_result(
                leak,
                IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY |
                    IMG_OPEN_FLAG_SAFE_REPAIR,
                0U,
                &io,
                &result) == IMG_STATUS_UNSUPPORTED &&
                result.image_state == IMG_IMAGE_STATE_REPAIRABLE,
            "qcow2 plugin read-only SAFE_REPAIR reports repairable leak");
        check(read_whole_file(leak) == before,
            "qcow2 plugin read-only SAFE_REPAIR leaves leak unchanged");
        check(
            open_plugin_result(
                leak,
                IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                0U,
                &io,
                &result) == IMG_STATUS_OK &&
                result.image_state == IMG_IMAGE_STATE_CLEAN,
            "qcow2 plugin writable SAFE_REPAIR repairs leak to clean");
        img_instance_close(&io);
    }

    {
        std::uint64_t l1_raw = 0U;
        std::uint64_t l2_raw = 0U;
        std::uint64_t data_cluster = 0U;

        check(get_l1(clean, h, 0U, &l1_raw) && (l1_raw & kL2OffsetMask) != 0U &&
                  get_l2(clean, l1_raw & kL2OffsetMask, 0U, &l2_raw) &&
                  (l2_raw & kL2OffsetMask) != 0U,
            "qcow2 matrix reads data cluster location");
        data_cluster = (l2_raw & kL2OffsetMask) / h.cluster_size();
        check(copy_file_to(clean, under) && set_refcount(under, h, data_cluster, 0U),
            "qcow2 matrix creates under-count image");
    }
    {
        const std::vector<std::uint8_t> before = read_whole_file(under);

        check(
            open_plugin_result(
                under,
                IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
                0U,
                &io,
                &result) == IMG_STATUS_LAYOUT_ERROR &&
                result.image_state == IMG_IMAGE_STATE_UNREPAIRABLE,
            "qcow2 plugin under-count reports unrepatriable");
        check(read_whole_file(under) == before,
            "qcow2 plugin under-count SAFE_REPAIR leaves file unchanged");
    }
}

} // namespace

int main()
{
    test_plugin_descriptor();
    test_create_layout_and_options();
    test_create_flags_and_protection();
    test_feature_and_header_validation();
    test_l1_l2_and_refcount_validation();
    test_data_plane_basic();
    test_data_plane_cow();
    test_large_allocation_and_table_growth();
    test_zero_cluster_semantics();
    test_zero_cluster_cow_and_validation();
    test_discard_and_reclaim();
    test_resize_grow_shrink();
    test_resize_errors_and_external_compat();
    test_backing_header_and_format_parsing();
    test_backing_path_policy();
    test_backing_chain_read_and_cow();
    test_backing_chain_cycles_and_depth();
    test_overlay_creation_and_cleanup();
    test_safe_repair_leaks();
    test_plugin_result_matrix();
    return test_report();
}
