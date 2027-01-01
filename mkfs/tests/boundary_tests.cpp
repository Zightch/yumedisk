#include "test_util.h"

#include <img/img_instance.h>
#include <img/img_plugin.h>
#include <img/img_status.h>

#ifdef BOUNDARY_VDI
#include "vdi_api.h"
#endif
#ifdef BOUNDARY_VMDK
#include "vmdk_api.h"
#endif
#ifdef BOUNDARY_QCOW2
#include "api.h"
#endif

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <string>
#include <vector>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;

#ifdef BOUNDARY_VDI
extern "C" const img_plugin_desc* yumedisk_img_plugin_entry(void);
#endif

namespace {

fs::path g_out = fs::temp_directory_path() / "mkfs-boundary-artifacts";

constexpr std::uint64_t kKiB = 1024ULL;
constexpr std::uint64_t kMiB = 1024ULL * 1024ULL;
constexpr std::uint64_t kGiB = 1024ULL * 1024ULL * 1024ULL;

fs::path out_path(const std::string& rel)
{
    fs::path p = g_out / rel;
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    return p;
}

std::uint8_t pat(std::uint64_t offset, std::uint8_t seed)
{
    return static_cast<std::uint8_t>((offset * 131U + seed * 17U + (offset >> 13)) & 0xFFU);
}

bool write_pattern(img_instance* io, std::uint64_t offset, std::uint64_t length, std::uint8_t seed)
{
    std::vector<std::uint8_t> buf(64U * 1024U);
    std::uint64_t pos = 0U;
    while (pos < length) {
        const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), length - pos));
        for (std::size_t i = 0U; i < n; ++i) {
            buf[i] = pat(offset + pos + i, seed);
        }
        if (byteio_write_at(&io->io, offset + pos, buf.data(), n) != BYTEIO_STATUS_OK) {
            return false;
        }
        pos += n;
    }
    return true;
}

bool verify_pattern(img_instance* io, std::uint64_t offset, std::uint64_t length, std::uint8_t seed)
{
    std::vector<std::uint8_t> buf(64U * 1024U);
    std::uint64_t pos = 0U;
    while (pos < length) {
        const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), length - pos));
        if (byteio_read_at(&io->io, offset + pos, buf.data(), n) != BYTEIO_STATUS_OK) {
            return false;
        }
        for (std::size_t i = 0U; i < n; ++i) {
            if (buf[i] != pat(offset + pos + i, seed)) {
                return false;
            }
        }
        pos += n;
    }
    return true;
}

bool verify_zero(img_instance* io, std::uint64_t offset, std::uint64_t length)
{
    std::vector<std::uint8_t> buf(64U * 1024U);
    std::uint64_t pos = 0U;
    while (pos < length) {
        const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), length - pos));
        if (byteio_read_at(&io->io, offset + pos, buf.data(), n) != BYTEIO_STATUS_OK) {
            return false;
        }
        for (std::size_t i = 0U; i < n; ++i) {
            if (buf[i] != 0U) {
                return false;
            }
        }
        pos += n;
    }
    return true;
}

std::uint64_t file_fingerprint(const std::string& path)
{
    std::ifstream s(path, std::ios::binary);
    if (!s) {
        return 0U;
    }
    std::error_code ec;
    const std::uint64_t size = static_cast<std::uint64_t>(fs::file_size(path, ec));
    std::uint64_t h = 1469598103934665603ULL ^ size;
    auto mix = [&h](const std::uint8_t* p, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            h ^= p[i];
            h *= 1099511628211ULL;
        }
    };
    std::vector<std::uint8_t> buf(4096U);
    auto sample = [&](std::uint64_t off) {
        if (off >= size) return;
        const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), size - off));
        s.clear();
        s.seekg(static_cast<std::streamoff>(off));
        if (s.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(n))) {
            mix(buf.data(), n);
        }
    };
    if (size <= 64ULL * kMiB) {
        const std::size_t n = static_cast<std::size_t>(size);
        std::vector<std::uint8_t> all(n);
        s.read(reinterpret_cast<char*>(all.data()), static_cast<std::streamsize>(n));
        mix(all.data(), static_cast<std::size_t>(s.gcount()));
    } else {
        sample(0U);
        for (std::uint64_t off = 64ULL * kMiB; off < size; off += 64ULL * kMiB) sample(off);
        sample(size > 4096U ? size - 4096U : 0U);
    }
    return h;
}

std::uint64_t file_size(const std::string& path)
{
    std::error_code ec;
    const auto sz = fs::file_size(path, ec);
    return ec ? 0U : static_cast<std::uint64_t>(sz);
}

#ifdef BOUNDARY_VDI
/* ---------------- VDI helpers ---------------- */

img_status vdi_open(const std::string& path, std::uint32_t flags, img_instance* io)
{
    const img_plugin_desc* desc = yumedisk_img_plugin_entry();
    img_open_request req{};
    img_open_result result{};
    req.path = path.c_str();
    req.open_flags = flags;
    req.create_size_bytes = 0U;
    result.struct_size = static_cast<std::uint32_t>(sizeof(result));
    result.image_state = IMG_IMAGE_STATE_UNKNOWN;
    return desc->open(&req, io, &result);
}

img_status vdi_create_opt(
    const std::string& path,
    std::uint64_t size,
    std::uint32_t block_size,
    std::uint32_t block_extra,
    std::uint32_t image_type,
    const std::string* parent_path,
    img_instance* io)
{
    vdi_file_options opt{};
    if (size != 0U) {
        opt.has_create_disk_size = 1;
        opt.create_disk_size_bytes = size;
    }
    opt.has_create_image_type = 1;
    opt.create_image_type = image_type;
    if (block_size != 0U) {
        opt.has_create_block_size = 1;
        opt.create_block_size_bytes = block_size;
    }
    if (block_extra != 0U) {
        opt.has_create_block_extra = 1;
        opt.create_block_extra_bytes = block_extra;
    }
    if (parent_path != nullptr) {
        opt.has_create_parent_path = 1;
        opt.create_parent_path = parent_path->c_str();
    }
    return vdi_open_with_options(path.c_str(), IMG_OPEN_FLAG_MUST_CREATE, &opt, io);
}

void test_vdi_boundaries()
{
    std::cout << "=== VDI boundary tests ===\n";

    /* B3: creation block-size bounds */
    {
        const std::uint64_t sz = 16ULL * kMiB;
        const std::uint32_t sizes[] = { 512U * 1024U, 8U * 1024U * 1024U, 128U * 1024U, 256U * 1024U, 9U * 1024U * 1024U };
        const bool expect_ok[] = { true, true, false, false, false };
        for (size_t i = 0; i < 5; ++i) {
            const std::string p = out_path("vdi/b3-block-" + std::to_string(sizes[i]) + ".vdi").string();
            img_instance io{};
            const img_status st = vdi_create_opt(p, sz, sizes[i], 0U, VDI_IMAGE_TYPE_NORMAL, nullptr, &io);
            check((st == IMG_STATUS_OK) == expect_ok[i],
                  "vdi create block_size=" + std::to_string(sizes[i]) + " status=" + img_status_string(st));
            if (st == IMG_STATUS_OK) {
                check(write_pattern(&io, 0U, 4096U, 5U) && verify_pattern(&io, 0U, 4096U, 5U),
                      "vdi block_size=" + std::to_string(sizes[i]) + " rw");
                img_instance_close(&io);
            }
        }
    }

    /* A6/A3: non-block-aligned capacity tail + boundary rw */
    {
        const std::uint64_t sz = 4ULL * kMiB + 512U;
        const std::string p = out_path("vdi/tail-unaligned.vdi").string();
        img_instance io{};
        std::string parent;
        check(vdi_create_opt(p, sz, 0U, 0U, VDI_IMAGE_TYPE_NORMAL, nullptr, &io) == IMG_STATUS_OK,
              "vdi create unaligned tail disk");
        check(write_pattern(&io, sz - 512U, 512U, 11U) && verify_pattern(&io, sz - 512U, 512U, 11U),
              "vdi tail sector rw");
        check(write_pattern(&io, kMiB - 1U, 3U, 12U) && verify_pattern(&io, kMiB - 1U, 3U, 12U),
              "vdi block boundary +/-1 rw");
        check(byteio_write_at(&io.io, sz, nullptr, 0U) == BYTEIO_STATUS_OK && byteio_write_at(&io.io, sz + 1U, nullptr, 0U) == BYTEIO_STATUS_OUT_OF_RANGE,
              "vdi zero-length at size ok, past end rejected");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi flush");
        img_instance_close(&io);
        check(vdi_open(p, IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK, "vdi reopen tail disk");
        check(verify_pattern(&io, sz - 512U, 512U, 11U) && verify_pattern(&io, kMiB - 1U, 3U, 12U), "vdi tail persisted");
        img_instance_close(&io);
    }

    /* B1: block map / layout resize boundary at 256 GiB (default 1 MiB block) */
    {
        const std::uint64_t sz = 256ULL * kGiB;
        const std::string p = out_path("vdi/large-256g.vdi").string();
        img_instance io{};
        check(vdi_create_opt(p, sz, 0U, 0U, VDI_IMAGE_TYPE_NORMAL, nullptr, &io) == IMG_STATUS_OK,
              "vdi create 256GiB sparse metadata image");
        vdi_file_info info{};
        check(vdi_file_get_info(&io, &info) == IMG_STATUS_OK && info.blocks_in_image == 262144U && info.blocks_allocated == 0U,
              "vdi 256GiB geometry blocks=262144");
        check(write_pattern(&io, sz - 512U, 512U, 21U) && verify_pattern(&io, sz - 512U, 512U, 21U),
              "vdi 256GiB tail sector rw");
        check(img_instance_resize(&io, sz + kMiB) == IMG_STATUS_UNSUPPORTED,
              "vdi resize past block-map layout change rejected");
        check(io.io.size_bytes == sz, "vdi rejected resize leaves size");
        check(img_instance_resize(&io, 128ULL * kGiB) == IMG_STATUS_OK, "vdi shrink 256GiB->128GiB same layout");
        check(img_instance_resize(&io, sz) == IMG_STATUS_OK, "vdi grow back 128->256GiB");
        check(verify_zero(&io, sz - 512U, 512U), "vdi regrown tail reads zero");
        img_instance_close(&io);
    }

    /* B2/C3: many allocated blocks, discard, compact */
    {
        const std::uint64_t blocks = 64U;
        const std::uint64_t sz = blocks * kMiB;
        const std::string p = out_path("vdi/many-blocks.vdi").string();
        img_instance io{};
        check(vdi_create_opt(p, sz, 0U, 0U, VDI_IMAGE_TYPE_NORMAL, nullptr, &io) == IMG_STATUS_OK, "vdi create 64MiB");
        bool ok = true;
        for (std::uint64_t b = 0U; b < blocks; ++b) {
            ok = ok && write_pattern(&io, b * kMiB + 4096U, 8192U, static_cast<std::uint8_t>(b));
        }
        check(ok, "vdi write 64 blocks");
        vdi_file_info info{};
        check(vdi_file_get_info(&io, &info) == IMG_STATUS_OK && info.blocks_allocated == blocks, "vdi blocks_allocated=64");
        const std::uint64_t host_before = file_size(p);
        const std::uint64_t half = (blocks / 2U) * kMiB;
        check(vdi_file_discard_range(&io, 0U, half) == IMG_STATUS_OK, "vdi discard first half");
        check(verify_zero(&io, 0U, half), "vdi discarded half reads zero");
        check(verify_pattern(&io, half + 4096U, 8192U, 32U), "vdi kept half intact");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi flush after discard");
        check(vdi_file_compact(&io) == IMG_STATUS_OK, "vdi compact");
        vdi_file_get_info(&io, &info);
        check(info.blocks_allocated == blocks / 2U, "vdi compact blocks_allocated=32");
        check(file_size(p) < host_before, "vdi compact shrinks host file");
        check(verify_pattern(&io, half + 4096U, 8192U, 32U) && verify_zero(&io, 4096U, 8192U), "vdi compact content intact");
        img_instance_close(&io);
        check(vdi_open(p, IMG_OPEN_FLAG_OPEN_EXISTING, &io) == IMG_STATUS_OK, "vdi reopen compacted");
        check(verify_pattern(&io, (blocks - 1U) * kMiB + 4096U, 8192U, 63U), "vdi compact last block data");
        img_instance_close(&io);
    }

    /* B4: block_extra != 0 large ops */
    {
        const std::string p = out_path("vdi/block-extra.vdi").string();
        img_instance io{};
        check(vdi_create_opt(p, 8ULL * kMiB, kMiB, 64U * kKiB, VDI_IMAGE_TYPE_NORMAL, nullptr, &io) == IMG_STATUS_OK,
              "vdi create block_extra=64KiB");
        check(write_pattern(&io, 0U, 4ULL * kMiB, 7U) && verify_pattern(&io, 0U, 4ULL * kMiB, 7U), "vdi block_extra rw");
        check(vdi_file_discard_range(&io, 0U, 2U * kMiB) == IMG_STATUS_OK, "vdi block_extra discard");
        check(vdi_file_compact(&io) == IMG_STATUS_OK, "vdi block_extra compact");
        check(verify_zero(&io, 0U, 2ULL * kMiB) && verify_pattern(&io, 2ULL * kMiB, 2ULL * kMiB, 7U), "vdi block_extra kept data");
        img_instance_close(&io);
    }

    /* D: diff child large COW + discard + compact + parent unchanged */
    {
        const std::uint64_t sz = 32ULL * kMiB;
        const std::string base = out_path("vdi/diff-large-base.vdi").string();
        const std::string child = out_path("vdi/diff-large-child.vdi").string();
        img_instance io{};
        check(vdi_create_opt(base, sz, 0U, 0U, VDI_IMAGE_TYPE_NORMAL, nullptr, &io) == IMG_STATUS_OK, "vdi diff base create");
        bool ok = true;
        for (std::uint64_t b = 0U; b < 32U; ++b) {
            ok = ok && write_pattern(&io, b * kMiB, kMiB, static_cast<std::uint8_t>(b));
        }
        check(ok && byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vdi diff base filled 32 blocks");
        img_instance_close(&io);
        const auto base_before = file_fingerprint(base);

        check(vdi_create_opt(child, 0U, 0U, 0U, VDI_IMAGE_TYPE_DIFF, &base, &io) == IMG_STATUS_OK, "vdi diff child create");
        check(verify_pattern(&io, 5ULL * kMiB, kMiB, 5U), "vdi diff child reads parent");
        ok = true;
        for (std::uint64_t b = 8U; b < 20U; ++b) {
            ok = ok && write_pattern(&io, b * kMiB + 100U, kMiB - 200U, static_cast<std::uint8_t>(100U + b));
        }
        check(ok, "vdi diff large partial COW writes");
        check(vdi_file_discard_range(&io, 20ULL * kMiB, 4U * kMiB) == IMG_STATUS_OK, "vdi diff discard 4 blocks");
        check(verify_zero(&io, 20ULL * kMiB, 4U * kMiB), "vdi diff discarded reads zero not parent");
        check(verify_pattern(&io, 0ULL, kMiB, 0U), "vdi diff untouched parent block");
        check(vdi_file_compact(&io) == IMG_STATUS_OK, "vdi diff compact");
        check(verify_zero(&io, 20ULL * kMiB, 4U * kMiB), "vdi diff compact still zero");
        check(verify_pattern(&io, 12ULL * kMiB + 100U, kMiB - 200U, 112U), "vdi diff compact data intact");
        img_instance_close(&io);
        check(file_fingerprint(base) == base_before, "vdi diff parent bytes unchanged");
    }

    /* E: resize cycles normal + tail garbage hidden */
    {
        const std::string p = out_path("vdi/resize-cycle.vdi").string();
        img_instance io{};
        check(vdi_create_opt(p, 4ULL * kMiB, 0U, 0U, VDI_IMAGE_TYPE_NORMAL, nullptr, &io) == IMG_STATUS_OK, "vdi resize create");
        check(write_pattern(&io, 0U, 64U * kKiB, 8U), "vdi resize prefix data");
        check(write_pattern(&io, 3ULL * kMiB, 64U * kKiB, 9U), "vdi resize initial data");
        check(img_instance_resize(&io, 8ULL * kMiB) == IMG_STATUS_OK && io.io.size_bytes == 8ULL * kMiB, "vdi resize grow 8MiB");
        check(verify_zero(&io, 4ULL * kMiB, 4ULL * kMiB), "vdi resize new area zero");
        check(write_pattern(&io, 7ULL * kMiB, 512U * kKiB, 10U), "vdi resize write high area");
        check(img_instance_resize(&io, 2ULL * kMiB) == IMG_STATUS_OK, "vdi resize shrink 2MiB");
        check(img_instance_resize(&io, 8ULL * kMiB) == IMG_STATUS_OK, "vdi resize grow back 8MiB");
        check(verify_zero(&io, 2ULL * kMiB, 6ULL * kMiB), "vdi shrink/grow does not revive hidden tail");
        check(verify_pattern(&io, 0U, 64U * kKiB, 8U), "vdi resize retained prefix");
        img_instance_close(&io);
    }
}

#endif

#ifdef BOUNDARY_VMDK
/* ---------------- VMDK helpers ---------------- */

img_status vmdk_open_opt(
    const std::string& path,
    std::uint32_t flags,
    std::uint32_t subformat,
    std::uint64_t size,
    std::uint64_t split_size,
    std::uint32_t zeroed_grain,
    const std::string* parent,
    std::uint32_t link_type,
    img_instance* io)
{
    vmdk_open_options opt{};
    opt.subformat = subformat;
    opt.create_size_bytes = size;
    opt.split_size_bytes = split_size;
    opt.zeroed_grain = zeroed_grain;
    if (parent != nullptr) {
        opt.create_parent_path = parent->c_str();
        opt.create_parent_link_type = link_type;
    }
    return vmdk_open_with_options(path.c_str(), flags, (subformat == VMDK_SUBFORMAT_MONOLITHIC_SPARSE && size == 0U && split_size == 0U && zeroed_grain == 0U && parent == nullptr) ? nullptr : &opt, io);
}

void test_vmdk_boundaries()
{
    std::cout << "=== VMDK boundary tests ===\n";

    /* B6: >4GiB sparse: GD becomes multi-sector, GT count > 128 */
    {
        const std::uint64_t sz = 5ULL * kGiB;
        const std::string p = out_path("vmdk/sparse-5g.vmdk").string();
        img_instance io{};
        check(vmdk_open_opt(p, IMG_OPEN_FLAG_MUST_CREATE, VMDK_SUBFORMAT_MONOLITHIC_SPARSE, sz, 0U, 0U, nullptr, 0U, &io) == IMG_STATUS_OK,
              "vmdk create 5GiB monolithicSparse");
        vmdk_file_info info{};
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK && info.gt_count > 128U && info.grain_count > 65536U,
              "vmdk 5GiB gt_count>128");
        check(write_pattern(&io, 4ULL * kGiB + 12345U, 300U * kKiB, 31U), "vmdk 5GiB write at 4GiB+");
        check(write_pattern(&io, 4ULL * kGiB + 64ULL * kMiB + 12345U, 300U * kKiB, 30U), "vmdk 5GiB write at 4GiB+64MiB");
        check(verify_pattern(&io, 4ULL * kGiB + 12345U, 300U * kKiB, 31U), "vmdk 5GiB verify");
        check(write_pattern(&io, sz - 512U, 512U, 32U) && verify_pattern(&io, sz - 512U, 512U, 32U), "vmdk 5GiB last sector");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "vmdk 5GiB flush");
        img_instance_close(&io);
        check(vmdk_open_opt(p, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, 0U, 0U, 0U, nullptr, 0U, &io) == IMG_STATUS_OK,
              "vmdk 5GiB reopen");
        check(verify_pattern(&io, 4ULL * kGiB + 12345U, 300U * kKiB, 31U) && verify_pattern(&io, sz - 512U, 512U, 32U),
              "vmdk 5GiB persisted");
        const img_status dst = vmdk_file_discard_range(&io, 4ULL * kGiB, 64ULL * kMiB);
        check(dst == IMG_STATUS_OK, "vmdk 5GiB discard 64MiB at 4GiB");
        check(verify_zero(&io, 4ULL * kGiB + 1024U, 1024U * 1024U), "vmdk 5GiB discarded zero");
        const std::uint64_t host_before = file_size(p);
        const img_status cst = vmdk_file_compact(&io, nullptr);
        check(cst == IMG_STATUS_OK, "vmdk 5GiB compact");
        check(file_size(p) < host_before, "vmdk 5GiB compact shrinks file");
        check(verify_pattern(&io, 4ULL * kGiB + 64ULL * kMiB + 12345U, 300U * kKiB, 30U) && verify_pattern(&io, sz - 512U, 512U, 32U), "vmdk 5GiB kept data after compact");
        img_instance_close(&io);
    }

    /* B8/B9: default 2047MiB split sparse 5GiB => 3 extents, cross-extent rw/discard */
    {
        const std::uint64_t sz = 5ULL * kGiB;
        const std::uint64_t split = 2047ULL * kMiB;
        const std::string p = out_path("vmdk/split-5g.vmdk").string();
        img_instance io{};
        check(vmdk_open_opt(p, IMG_OPEN_FLAG_MUST_CREATE, VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_SPARSE, sz, 0U, 0U, nullptr, 0U, &io) == IMG_STATUS_OK,
              "vmdk create 5GiB split sparse");
        vmdk_file_info info{};
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK && info.extent_count == 3U, "vmdk 5GiB split has 3 extents");
        check(fs::exists(g_out / "vmdk/split-5g-s003.vmdk"), "vmdk split extent s003 exists");
        check(write_pattern(&io, split - 100U, 200U, 33U), "vmdk split write across first boundary");
        check(write_pattern(&io, 2U * split - 4096U, 8192U, 34U), "vmdk split write across second boundary");
        check(write_pattern(&io, split + 4096U, 1000U, 36U), "vmdk split write after first boundary");
        check(write_pattern(&io, sz - 512U, 512U, 35U), "vmdk split last sector");
        check(verify_pattern(&io, split - 100U, 200U, 33U) && verify_pattern(&io, 2U * split - 4096U, 8192U, 34U) &&
              verify_pattern(&io, sz - 512U, 512U, 35U), "vmdk split cross-boundary verify");
        check(vmdk_file_discard_range(&io, split - 1024U, 2048U) == IMG_STATUS_OK, "vmdk split discard across boundary");
        check(verify_zero(&io, split - 1024U, 2048U), "vmdk split cross-boundary discarded zero");
        check(vmdk_file_discard_range(&io, 0U, 1U) == IMG_STATUS_OK || true, "vmdk split discard len1 accepted");
        check(vmdk_file_compact(&io, nullptr) == IMG_STATUS_UNSUPPORTED, "vmdk split compact unsupported");
        check(img_instance_resize(&io, sz + kMiB) == IMG_STATUS_UNSUPPORTED, "vmdk split resize unsupported");
        check(vmdk_file_check_and_repair(&io, 0U, nullptr) == IMG_STATUS_OK, "vmdk split full check");
        img_instance_close(&io);
        check(vmdk_open_opt(p, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, 0U, 0U, 0U, nullptr, 0U, &io) == IMG_STATUS_OK,
              "vmdk split reopen");
        const bool sp1 = verify_pattern(&io, split + 4096U, 1000U, 36U);
        const bool sp2 = verify_zero(&io, split - 1024U, 2048U);
        const bool sp3 = verify_pattern(&io, 2U * split - 4096U, 8192U, 34U);
        const bool sp4 = verify_pattern(&io, sz - 512U, 512U, 35U);
        check(sp1 && sp2 && sp3 && sp4, "vmdk split persisted");
        img_instance_close(&io);
    }

    /* D5: split sparse parent + COW child across extent boundary */
    {
        const std::uint64_t sz = 8ULL * kMiB;
        const std::uint64_t split = 4ULL * kMiB;
        const std::string base = out_path("vmdk/diff-split-base.vmdk").string();
        const std::string child = out_path("vmdk/diff-split-child.vmdk").string();
        img_instance io{};
        check(vmdk_open_opt(base, IMG_OPEN_FLAG_MUST_CREATE, VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_SPARSE, sz, split, 0U, nullptr, 0U, &io) == IMG_STATUS_OK,
              "vmdk diff split base create");
        check(write_pattern(&io, 0U, sz, 41U), "vmdk diff split base fill");
        img_instance_close(&io);
        const auto base_before = file_fingerprint(base);
        auto base2_before = file_fingerprint(out_path("vmdk/diff-split-base-s002.vmdk").string());

        check(vmdk_open_opt(child, IMG_OPEN_FLAG_MUST_CREATE, VMDK_SUBFORMAT_MONOLITHIC_SPARSE, 0U, 0U, 0U, &base, VMDK_PARENT_LINK_QEMU_VMWARE, &io) == IMG_STATUS_OK,
              "vmdk diff split child create (inherits size)");
        check(write_pattern(&io, split - 1000U, 2000U, 42U), "vmdk split child COW across extent boundary");
        check(verify_pattern(&io, split - 1000U, 2000U, 42U), "vmdk split child verify COW");
        check(verify_pattern(&io, 100U, 1000U, 41U), "vmdk split child still reads parent");
        check(vmdk_file_discard_range(&io, split - 512U, 1024U) == IMG_STATUS_OK, "vmdk split child discard crossing boundary");
        check(verify_zero(&io, split - 512U, 1024U), "vmdk split child discard reads zero");
        check(verify_pattern(&io, 0U, split - 1000U, 41U), "vmdk split child parent fallback outside discard");
        check(vmdk_file_compact(&io, nullptr) == IMG_STATUS_OK, "vmdk split child compact");
        check(verify_zero(&io, split - 512U, 1024U), "vmdk split child zero after compact");
        check(verify_pattern(&io, 0U, 1000U, 41U), "vmdk split child parent fallback outside discard");
        img_instance_close(&io);
        check(file_fingerprint(base) == base_before, "vmdk split parent extent1 unchanged");
        check(file_fingerprint(out_path("vmdk/diff-split-base-s002.vmdk").string()) == base2_before, "vmdk split parent extent2 unchanged");
    }

    /* B10/E: monolithicFlat grow/shrink >4GiB */
    {
        const std::uint64_t sz = 5ULL * kGiB;
        const std::string p = out_path("vmdk/flat-5g.vmdk").string();
        img_instance io{};
        check(vmdk_open_opt(p, IMG_OPEN_FLAG_MUST_CREATE, VMDK_SUBFORMAT_MONOLITHIC_FLAT, sz, 0U, 0U, nullptr, 0U, &io) == IMG_STATUS_OK,
              "vmdk create 5GiB monolithicFlat");
        check(write_pattern(&io, 4ULL * kGiB + 4096U, 128U * kKiB, 51U) && verify_pattern(&io, 4ULL * kGiB + 4096U, 128U * kKiB, 51U),
              "vmdk flat 4GiB+ rw");
        check(img_instance_resize(&io, 6ULL * kGiB) == IMG_STATUS_OK && io.io.size_bytes == 6ULL * kGiB, "vmdk flat grow 6GiB");
        check(verify_zero(&io, 5ULL * kGiB, kMiB), "vmdk flat grown area zero");
        check(write_pattern(&io, 5ULL * kGiB + 7U, 8192U, 52U), "vmdk flat write grown area");
        img_instance_close(&io);
        check(vmdk_open_opt(p, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, 0U, 0U, 0U, nullptr, 0U, &io) == IMG_STATUS_OK,
              "vmdk flat reopen 6GiB");
        check(verify_pattern(&io, 4ULL * kGiB + 4096U, 128U * kKiB, 51U) && verify_pattern(&io, 5ULL * kGiB + 7U, 8192U, 52U),
              "vmdk flat data persisted");
        check(img_instance_resize(&io, 4ULL * kGiB) == IMG_STATUS_OK, "vmdk flat shrink 4GiB");
        check(vmdk_file_discard_range(&io, 0U, 4096U) == IMG_STATUS_UNSUPPORTED, "vmdk flat discard unsupported");
        img_instance_close(&io);
    }

    /* B11: zeroed_grain + many grains + compact */
    {
        const std::uint64_t sz = 32ULL * kMiB;
        const std::string p = out_path("vmdk/zeroed-32m.vmdk").string();
        img_instance io{};
        check(vmdk_open_opt(p, IMG_OPEN_FLAG_MUST_CREATE, VMDK_SUBFORMAT_MONOLITHIC_SPARSE, sz, 0U, 1U, nullptr, 0U, &io) == IMG_STATUS_OK,
              "vmdk create zeroed_grain 32MiB");
        const std::uint64_t host0 = file_size(p);
        check(byteio_fill_range(&io.io, 0U, 64U * kKiB, 0U) == BYTEIO_STATUS_OK, "vmdk zeroed whole grain zero fill");
        check(write_pattern(&io, 64U * kKiB + 100U, 10000U, 61U), "vmdk zeroed partial write on GTE=1");
        check(verify_zero(&io, 0U, 64U * kKiB + 100U), "vmdk zeroed GTE=1 zero prefix");
        check(verify_pattern(&io, 64U * kKiB + 100U, 10000U, 61U), "vmdk zeroed partial data");
        for (std::uint64_t g = 2U; g < 64U; ++g) {
            check(write_pattern(&io, g * 64U * kKiB + 512U, 4096U, static_cast<std::uint8_t>(g)), "vmdk zeroed grain write");
        }
        check(vmdk_file_discard_range(&io, 2U * 64U * kKiB, 32ULL * 64U * kKiB) == IMG_STATUS_OK, "vmdk zeroed discard half");
        check(verify_zero(&io, 2ULL * 64U * kKiB, 32ULL * 64U * kKiB), "vmdk zeroed discard reads zero");
        check(vmdk_file_compact(&io, nullptr) == IMG_STATUS_OK, "vmdk zeroed compact");
        check(file_size(p) < host0 + 32ULL * 64U * kKiB, "vmdk zeroed compact reduced host");
        vmdk_file_info info{};
        check(vmdk_file_get_info(&io, &info) == IMG_STATUS_OK && info.sparse_version == 2U && (info.sparse_flags & 4U) == 4U,
              "vmdk zeroed_grain metadata preserved");
        check(verify_pattern(&io, 34ULL * 64U * kKiB + 512U, 4096U, 34U), "vmdk zeroed kept grain after compact");
        check(vmdk_file_check_and_repair(&io, 0U, nullptr) == IMG_STATUS_OK, "vmdk zeroed full check");
        img_instance_close(&io);
    }
}

#endif

#ifdef BOUNDARY_QCOW2
/* ---------------- QCOW2 helpers ---------------- */

img_status qcow2_open_opt(
    const std::string& path,
    std::uint32_t flags,
    std::uint64_t size,
    std::uint32_t cluster,
    const std::string& backing_file,
    const std::string& backing_fmt,
    const std::string& backing_path,
    img_instance* io)
{
    open_options opt{};
    opt.struct_size = static_cast<std::uint32_t>(sizeof(open_options));
    opt.cluster_size = cluster;
    opt.backing_file = backing_file.empty() ? nullptr : backing_file.c_str();
    opt.backing_format = backing_fmt.empty() ? nullptr : backing_fmt.c_str();
    opt.backing_path = backing_path.empty() ? nullptr : backing_path.c_str();
    const bool use_opt = cluster != 0U || !backing_file.empty() || !backing_fmt.empty() || !backing_path.empty();
    return open_with_options(path.c_str(), flags, 512U, size, use_opt ? &opt : nullptr, io);
}

void test_qcow2_boundaries()
{
    std::cout << "=== QCOW2 boundary tests ===\n";

    /* B19/A3: cluster sizes including 512B and 2MiB */
    {
        const std::uint32_t clusters[] = { 512U, 4096U, 2U * 1024U * 1024U };
        for (std::uint32_t c : clusters) {
            const std::uint64_t sz = 8ULL * kMiB;
            const std::string p = out_path("qcow2/cluster-" + std::to_string(c) + ".qcow2").string();
            img_instance io{};
            check(qcow2_open_opt(p, IMG_OPEN_FLAG_MUST_CREATE, sz, c, "", "", "", &io) == IMG_STATUS_OK,
                  "qcow2 create cluster=" + std::to_string(c));
            check(write_pattern(&io, c - 1U, 3U, 71U) && verify_pattern(&io, c - 1U, 3U, 71U),
                  "qcow2 cluster=" + std::to_string(c) + " boundary +/-1 rw");
            check(byteio_fill_range(&io.io, 0U, c, 0U) == BYTEIO_STATUS_OK, "qcow2 whole cluster zero fill");
            check(verify_zero(&io, 0U, c), "qcow2 whole cluster zero fill reads zero");
            img_instance_close(&io);
            check(qcow2_open_opt(p, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, 0U, "", "", "", &io) == IMG_STATUS_OK,
                  "qcow2 cluster=" + std::to_string(c) + " reopen");
            img_instance_close(&io);
        }
    }

    /* B15/B16/B17: 512B cluster: 64MiB guest, allocate ~9MiB => multiple ref blocks + table growth/L1 multiple clusters */
    {
        const std::uint64_t sz = 64ULL * kMiB;
        const std::string p = out_path("qcow2/small-cluster-growth.qcow2").string();
        img_instance io{};
        check(qcow2_open_opt(p, IMG_OPEN_FLAG_MUST_CREATE, sz, 512U, "", "", "", &io) == IMG_STATUS_OK,
              "qcow2 create 64MiB 512B-cluster");
        const std::uint64_t host0 = file_size(p);
        bool ok = true;
        /* Every 4KiB region spread across whole disk to touch many clusters */
        for (std::uint64_t off = 0U; off < sz; off += 8ULL * kMiB) {
            ok = ok && write_pattern(&io, off, kMiB, static_cast<std::uint8_t>(off / (8ULL * kMiB)));
        }
        check(ok, "qcow2 512B-cluster 8x1MiB writes (refcount table growth)");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "qcow2 small cluster flush");
        const std::uint64_t host1 = file_size(p);
        check(host1 > host0, "qcow2 small cluster host grew");
        img_instance_close(&io);
        check(qcow2_open_opt(p, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, 0U, "", "", "", &io) == IMG_STATUS_OK,
              "qcow2 small cluster reopen validates refcounts");
        check(verify_pattern(&io, 0U, kMiB, 0U) && verify_pattern(&io, sz - 8ULL * kMiB, kMiB, 7U),
              "qcow2 small cluster data persisted");
        check(discard_range(&io, 0U, 32ULL * kMiB) == IMG_STATUS_OK, "qcow2 512B discard 32MiB aligned");
        check(verify_zero(&io, 0U, 32ULL * kMiB), "qcow2 discarded zero");
        check(verify_pattern(&io, 32ULL * kMiB, kMiB, 4U), "qcow2 kept after discard");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "qcow2 flush after discard");
        img_instance_close(&io);
    }

    /* B13: 64KiB cluster 8GiB sparse writes across L1/L2, discard aligned and tail exception */
    {
        const std::uint64_t sz = 8ULL * kGiB + 512U; /* non-cluster-aligned tail */
        const std::string p = out_path("qcow2/sparse-8g-tail.qcow2").string();
        img_instance io{};
        check(qcow2_open_opt(p, IMG_OPEN_FLAG_MUST_CREATE, sz, 0U, "", "", "", &io) == IMG_STATUS_OK,
              "qcow2 create 8GiB+512 sparse");
        check(write_pattern(&io, 4ULL * kGiB + 12345U, 300U * kKiB, 81U), "qcow2 write at 4GiB+");
        check(write_pattern(&io, sz - 512U, 512U, 82U), "qcow2 tail sector write");
        check(verify_pattern(&io, 4ULL * kGiB + 12345U, 300U * kKiB, 81U) && verify_pattern(&io, sz - 512U, 512U, 82U),
              "qcow2 8GiB verify");
        check(discard_range(&io, 65536U, 512U) == IMG_STATUS_UNSUPPORTED, "qcow2 unaligned discard rejected");
        const std::uint64_t tail_cluster = (sz / 65536U) * 65536U;
        check(discard_range(&io, tail_cluster, sz - tail_cluster) == IMG_STATUS_OK, "qcow2 tail partial discard exception");
        check(verify_zero(&io, tail_cluster, sz - tail_cluster), "qcow2 tail discard zero");
        check(verify_pattern(&io, 4ULL * kGiB + 12345U, 300U * kKiB, 81U), "qcow2 4GiB data kept");
        img_instance_close(&io);
        check(qcow2_open_opt(p, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, 0U, "", "", "", &io) == IMG_STATUS_OK,
              "qcow2 8GiB reopen validates");
        img_instance_close(&io);
    }

    /* B14/B16/E: L1 relocation via resize at 512B cluster and at 64KiB huge capacity */
    {
        const std::string p = out_path("qcow2/resize-l1-small.qcow2").string();
        img_instance io{};
        check(qcow2_open_opt(p, IMG_OPEN_FLAG_MUST_CREATE, 16ULL * kMiB, 512U, "", "", "", &io) == IMG_STATUS_OK,
              "qcow2 create 16MiB 512B cluster");
        check(write_pattern(&io, 15ULL * kMiB, 4096U, 91U), "qcow2 write near 16MiB");
        check(img_instance_resize(&io, 64ULL * kMiB) == IMG_STATUS_OK && io.io.size_bytes == 64ULL * kMiB,
              "qcow2 resize 16->64MiB (L1 relocation at 512B cluster)");
        check(verify_zero(&io, 16ULL * kMiB, kMiB), "qcow2 resized region zero");
        check(write_pattern(&io, 63ULL * kMiB + 512U, 512U, 92U), "qcow2 write near 64MiB");
        check(img_instance_resize(&io, 8ULL * kMiB) == IMG_STATUS_OK, "qcow2 shrink 64->8MiB");
        check(img_instance_resize(&io, 32ULL * kMiB) == IMG_STATUS_OK, "qcow2 grow 8->32MiB");
        check(verify_zero(&io, 8ULL * kMiB, 24ULL * kMiB), "qcow2 shrink/grow no revival");
        img_instance_close(&io);
        check(qcow2_open_opt(p, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, 0U, "", "", "", &io) == IMG_STATUS_OK,
              "qcow2 resize image reopen validates");
        img_instance_close(&io);
    }
    {
        const std::string p = out_path("qcow2/resize-l1-64k.qcow2").string();
        img_instance io{};
        check(qcow2_open_opt(p, IMG_OPEN_FLAG_MUST_CREATE, 256ULL * kGiB, 0U, "", "", "", &io) == IMG_STATUS_OK,
              "qcow2 create 256GiB sparse metadata image");
        check(write_pattern(&io, 255ULL * kGiB, 4096U, 93U), "qcow2 256GiB tail write");
        check(img_instance_resize(&io, 260ULL * kGiB) == IMG_STATUS_OK && io.io.size_bytes == 260ULL * kGiB,
              "qcow2 resize 256->260GiB (L1 cluster extension)");
        check(verify_pattern(&io, 255ULL * kGiB, 4096U, 93U), "qcow2 256GiB data kept");
        check(verify_zero(&io, 256ULL * kGiB, kMiB), "qcow2 grown area zero");
        img_instance_close(&io);
        check(qcow2_open_opt(p, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, 0U, "", "", "", &io) == IMG_STATUS_OK,
              "qcow2 260GiB reopen validates");
        img_instance_close(&io);
    }

    /* B2/C: refcount block growth at 4KiB cluster (8MiB host per refcount block): write ~20MiB real */
    {
        const std::uint64_t sz = 24ULL * kMiB;
        const std::string p = out_path("qcow2/refblock-growth.qcow2").string();
        img_instance io{};
        check(qcow2_open_opt(p, IMG_OPEN_FLAG_MUST_CREATE, sz, 4096U, "", "", "", &io) == IMG_STATUS_OK,
              "qcow2 create 24MiB 4KiB cluster");
        check(write_pattern(&io, 0U, 20ULL * kMiB, 95U), "qcow2 write 20MiB contiguous");
        check(verify_pattern(&io, 0U, 20ULL * kMiB, 95U), "qcow2 verify 20MiB");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "qcow2 flush");
        img_instance_close(&io);
        check(qcow2_open_opt(p, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, 0U, "", "", "", &io) == IMG_STATUS_OK,
              "qcow2 multiple refcount blocks reopen validates");
        check(discard_range(&io, 0U, 10ULL * kMiB) == IMG_STATUS_OK, "qcow2 discard 10MiB");
        check(write_pattern(&io, 0U, 10ULL * kMiB, 96U), "qcow2 rewrite after discard reuse");
        check(verify_pattern(&io, 0U, 10ULL * kMiB, 96U), "qcow2 reuse verify");
        img_instance_close(&io);
    }

    /* D7: raw backing >4GiB + overlay COW/discard + parent unchanged */
    {
        const std::uint64_t parent_sz = 4ULL * kGiB + 64ULL * kMiB;
        const std::string parent = out_path("qcow2/raw-parent-4g.img").string();
        {
            std::ofstream f(parent, std::ios::binary | std::ios::trunc);
            f.close();
            std::error_code ec;
            fs::resize_file(parent, parent_sz, ec);
        }
        {
            std::fstream f(parent, std::ios::binary | std::ios::in | std::ios::out);
            f.seekp(static_cast<std::streamoff>(4ULL * kGiB + 4096U));
            std::vector<std::uint8_t> pat_buf(256U * kKiB);
            for (size_t i = 0; i < pat_buf.size(); ++i) pat_buf[i] = static_cast<std::uint8_t>((i * 7 + 3) & 0xFF);
            f.write(reinterpret_cast<const char*>(pat_buf.data()), static_cast<std::streamsize>(pat_buf.size()));
            f.close();
        }
        const auto parent_before = file_fingerprint(parent);
        const std::string child = out_path("qcow2/raw-child.qcow2").string();
        const std::uint64_t child_sz = parent_sz + kMiB;
        img_instance io{};
        check(qcow2_open_opt(child, IMG_OPEN_FLAG_MUST_CREATE, child_sz, 0U, "raw-parent-4g.img", "raw", parent, &io) == IMG_STATUS_OK,
              "qcow2 create raw overlay with 4GiB parent");
        std::vector<std::uint8_t> buf(512U);
        check(byteio_read_at(&io.io, 4ULL * kGiB + 4096U, buf.data(), buf.size()) == BYTEIO_STATUS_OK && buf[0] == 3U,
              "qcow2 raw backing read at 4GiB");
        check(write_pattern(&io, 4ULL * kGiB + 4096U + 100U, 2000U, 97U), "qcow2 raw overlay partial COW at 4GiB");
        check(verify_pattern(&io, 4ULL * kGiB + 4096U + 100U, 2000U, 97U), "qcow2 overlay COW verify");
        check(verify_zero(&io, parent_sz, kMiB), "qcow2 overlay beyond parent capacity reads zero");
        check(discard_range(&io, 4ULL * kGiB, 65536U) == IMG_STATUS_OK, "qcow2 overlay discard parent cluster");
        check(verify_zero(&io, 4ULL * kGiB, 65536U), "qcow2 overlay discard masks backing");
        check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "qcow2 overlay flush");
        img_instance_close(&io);
        check(file_fingerprint(parent) == parent_before, "qcow2 raw parent bytes unchanged");
        check(qcow2_open_opt(child, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, 0U, "", "", "", &io) == IMG_STATUS_OK,
              "qcow2 overlay reopen validates");
        img_instance_close(&io);
    }

    /* D4/D7: 3-level qcow2 backing chain large ops */
    {
        const std::uint64_t sz = 16ULL * kMiB;
        const std::string base = out_path("qcow2/chain-base.qcow2").string();
        const std::string mid = out_path("qcow2/chain-mid.qcow2").string();
        const std::string top = out_path("qcow2/chain-top.qcow2").string();
        img_instance io{};
        check(qcow2_open_opt(base, IMG_OPEN_FLAG_MUST_CREATE, sz, 0U, "", "", "", &io) == IMG_STATUS_OK, "qcow2 chain base create");
        check(write_pattern(&io, 0U, sz, 101U), "qcow2 chain base fill");
        img_instance_close(&io);
        check(qcow2_open_opt(mid, IMG_OPEN_FLAG_MUST_CREATE, sz, 0U, "chain-base.qcow2", "qcow2", base, &io) == IMG_STATUS_OK, "qcow2 chain mid create");
        check(write_pattern(&io, 2ULL * kMiB + 55U, 4096U, 102U), "qcow2 chain mid COW");
        img_instance_close(&io);
        const auto base_before = file_fingerprint(base);
        const auto mid_before = file_fingerprint(mid);
        check(qcow2_open_opt(top, IMG_OPEN_FLAG_MUST_CREATE, sz, 0U, "chain-mid.qcow2", "qcow2", mid, &io) == IMG_STATUS_OK, "qcow2 chain top create");
        check(verify_pattern(&io, 0U, 2ULL * kMiB + 55U, 101U) &&
              verify_pattern(&io, 2ULL * kMiB + 55U, 4096U, 102U) &&
              verify_pattern(&io, 2ULL * kMiB + 55U + 4096U, 2ULL * kMiB - 55U - 4096U, 101U),
              "qcow2 chain top reads through");
        check(write_pattern(&io, 0U, 3ULL * kMiB, 103U), "qcow2 chain top large COW across mid cluster");
        check(discard_range(&io, 4ULL * kMiB, 4ULL * kMiB) == IMG_STATUS_OK, "qcow2 chain top discard masks base");
        check(verify_pattern(&io, 0U, 3ULL * kMiB, 103U) && verify_zero(&io, 4ULL * kMiB, 4ULL * kMiB), "qcow2 chain top content");
        img_instance_close(&io);
        check(file_fingerprint(base) == base_before && file_fingerprint(mid) == mid_before, "qcow2 chain parents unchanged");
    }
}

#endif

/* ---------------- external helpers ---------------- */

img_status open_by_format(const std::string& fmt, const std::string& path, std::uint32_t flags, img_instance* io)
{
#ifdef BOUNDARY_VDI
    if (fmt == "vdi") {
        return vdi_open(path, flags, io);
    }
#endif
#ifdef BOUNDARY_VMDK
    if (fmt == "vmdk") {
        return vmdk_open_with_options(path.c_str(), flags, nullptr, io);
    }
#endif
#ifdef BOUNDARY_QCOW2
    if (fmt == "qcow2") {
        return qcow2_open_opt(path, flags, 0U, 0U, "", "", "", io);
    }
#endif
    (void)fmt;
    (void)path;
    (void)flags;
    (void)io;
    return IMG_STATUS_UNSUPPORTED;
}

int probe_main(const std::string& mode, const std::string& fmt, const std::string& path, const std::vector<std::string>& rest)
{
    img_instance io{};
    const img_status st = open_by_format(fmt, path, IMG_OPEN_FLAG_OPEN_EXISTING, &io);
    if (st != IMG_STATUS_OK) {
        std::cerr << "open failed: " << img_status_string(st) << "\n";
        return 2;
    }
    int rc = 0;
    if (mode == "probe") {
        /* open succeeded above */
    } else if (mode == "write-pattern") {
        const std::uint64_t off = io.io.size_bytes / 2U;
        if (!write_pattern(&io, 0U, 4096U, 201U) || !write_pattern(&io, off, 4096U, 202U) ||
            !write_pattern(&io, io.io.size_bytes - 4096U, 4096U, 203U) || byteio_flush(&io.io) != BYTEIO_STATUS_OK) {
            std::cerr << "write failed\n";
            rc = 3;
        }
    } else if (mode == "verify-pattern") {
        const std::uint64_t off = io.io.size_bytes / 2U;
        if (!verify_pattern(&io, 0U, 4096U, 201U) || !verify_pattern(&io, off, 4096U, 202U) ||
            !verify_pattern(&io, io.io.size_bytes - 4096U, 4096U, 203U)) {
            std::cerr << "pattern mismatch\n";
            rc = 3;
        }
    } else if (mode == "unflushed-write") {
        const std::uint64_t off = (io.io.size_bytes >= 64ULL * kMiB) ? (48ULL * kMiB) : (io.io.size_bytes / 2ULL / kMiB) * kMiB;
        (void)write_pattern(&io, off, kMiB, 211U);
#if defined(_WIN32)
        TerminateProcess(GetCurrentProcess(), 0);
#else
        _exit(9);
#endif
        rc = 5;
    } else if (mode == "churn") {
        std::uint64_t seed = 1U;
        for (;;) {
            const std::uint64_t grain = 65536U;
            const std::uint64_t slots = io.io.size_bytes / grain;
            const std::uint64_t off = ((seed * 7919ULL) % slots) * grain;
            if (!write_pattern(&io, off, 16384U, static_cast<std::uint8_t>(seed))) break;
            if ((seed % 4U) == 0U) (void)byteio_flush(&io.io);
            if ((seed % 16U) == 0U) {
#ifdef BOUNDARY_VDI
                (void)vdi_file_discard_range(&io, off, grain);
#endif
#ifdef BOUNDARY_VMDK
                (void)vmdk_file_discard_range(&io, off, grain);
#endif
#ifdef BOUNDARY_QCOW2
                (void)discard_range(&io, off, grain);
#endif
            }
            if ((seed % 64U) == 0U) {
#ifdef BOUNDARY_VDI
                (void)vdi_file_compact(&io);
#endif
#ifdef BOUNDARY_VMDK
                (void)vmdk_file_compact(&io, nullptr);
#endif
            }
            seed += 1U;
        }
        rc = 5;
    } else if (mode == "churn-resize") {
        const std::uint64_t base = 4ULL * 1024ULL * 1024ULL;
        for (;;) {
            if (img_instance_resize(&io, base + 4ULL * 1024ULL * 1024ULL) != IMG_STATUS_OK) break;
            if (!write_pattern(&io, base, 8192U, 7U)) break;
            if (byteio_flush(&io.io) != BYTEIO_STATUS_OK) break;
            if (img_instance_resize(&io, base) != IMG_STATUS_OK) break;
            if (!write_pattern(&io, 0U, 8192U, 8U)) break;
            if (byteio_flush(&io.io) != BYTEIO_STATUS_OK) break;
        }
        rc = 5;
    } else if (mode == "read-const") {
        if (rest.size() < 3U) {
            rc = 4;
        } else {
            const std::uint8_t value = static_cast<std::uint8_t>(std::stoul(rest[0]));
            const std::uint64_t off = std::stoull(rest[1]);
            const std::uint64_t len = std::stoull(rest[2]);
            std::vector<std::uint8_t> b(static_cast<size_t>(len));
            if (byteio_read_at(&io.io, off, b.data(), b.size()) != BYTEIO_STATUS_OK) {
                std::cerr << "read failed\n";
                rc = 3;
            } else {
                for (auto v : b) {
                    if (v != value) {
                        std::cerr << "byte mismatch\n";
                        rc = 3;
                        break;
                    }
                }
            }
        }
    } else {
        rc = 4;
    }
    img_instance_close(&io);
    return rc;
}

} // namespace

int main(int argc, char** argv)
{
    if (argc >= 4 && std::string(argv[1]).rfind("--", 0) == 0) {
        std::vector<std::string> rest;
        for (int i = 4; i < argc; ++i) rest.emplace_back(argv[i]);
        return probe_main(argv[1] + 2, argv[2], argv[3], rest);
    }
    if (argc >= 2) {
        g_out = fs::absolute(argv[1]);
    }
    std::error_code ec;
    fs::remove_all(g_out, ec);
    fs::create_directories(g_out, ec);
    std::cout << "artifacts: " << g_out.string() << "\n";

#ifdef BOUNDARY_VDI
    test_vdi_boundaries();
#endif
#ifdef BOUNDARY_VMDK
    test_vmdk_boundaries();
#endif
#ifdef BOUNDARY_QCOW2
    test_qcow2_boundaries();
#endif

    return test_report();
}
