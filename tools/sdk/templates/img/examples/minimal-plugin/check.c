/* Load the actual plugin, create a fresh test file, then verify persistence. */
#include <img/img_plugin.h>
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

static int roundtrip(const img_plugin_desc* plugin)
{
    img_open_request request = {"roundtrip.ydex", IMG_OPEN_FLAG_MUST_CREATE, 512, 65536, NULL, 0};
    img_open_result result = {sizeof(result), IMG_IMAGE_STATE_UNKNOWN};
    img_instance image;
    img_status status = plugin->open(&request, &image, &result);
    if (status != IMG_STATUS_OK) {
        fprintf(stderr, "exclusive create failed: %d (existing file left untouched)\n", status);
        return 1;
    }
    byteio* io = &image.io;
    int ok = img_instance_is_complete(&image) && result.image_state == IMG_IMAGE_STATE_CLEAN &&
             io->size_bytes == request.create_size_bytes &&
             byteio_fill_range(io, 0, io->size_bytes, '!') == BYTEIO_STATUS_OK &&
             byteio_write_at(io, 1, "abc", 3) == BYTEIO_STATUS_OK &&
             byteio_flush(io) == BYTEIO_STATUS_OK;
    img_instance_close(&image);

    request.open_flags = IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY;
    if (ok && plugin->open(&request, &image, &result) == IMG_STATUS_OK) {
        char bytes[5];
        ok = byteio_read_at(&image.io, 0, bytes, sizeof(bytes)) == BYTEIO_STATUS_OK &&
             !memcmp(bytes, "!abc!", sizeof(bytes)) &&
             byteio_write_at(&image.io, 0, bytes, 1) == BYTEIO_STATUS_READ_ONLY &&
             byteio_fill_range(&image.io, 65536, 1, 0) == BYTEIO_STATUS_OUT_OF_RANGE &&
             img_instance_resize(&image, 512) == IMG_STATUS_UNSUPPORTED;
        img_instance_close(&image);
    } else ok = 0;
    return remove(request.path) != 0 || !ok;
}

int main(int argc, char** argv)
{
    if (argc != 2) return 2;
#ifdef _WIN32
    HMODULE lib = LoadLibraryA(argv[1]);
    if (!lib) return 2;
    img_plugin_entry_fn entry = (img_plugin_entry_fn)GetProcAddress(lib, IMG_PLUGIN_ENTRY_SYMBOL);
#else
    void* lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!lib) return 2;
    img_plugin_entry_fn entry = (img_plugin_entry_fn)dlsym(lib, IMG_PLUGIN_ENTRY_SYMBOL);
#endif
    const img_plugin_desc* desc = entry ? entry() : NULL;
    if (!desc || desc->abi_version != IMG_PLUGIN_ABI_VERSION ||
        desc->struct_size != sizeof(*desc) || !desc->open) return 2;
    return roundtrip(desc);
}
