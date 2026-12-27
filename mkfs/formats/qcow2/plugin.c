#include "api.h"

#include <img/img_plugin.h>

static const char* const extensions[] = { ".qcow2" };

static img_status plugin_open(
    const img_open_request* request,
    img_io* out_io)
{
    if ((request == NULL) || (out_io == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    return open_with_options(
        request->path,
        request->open_flags,
        request->sector_size,
        request->create_size_bytes,
        NULL,
        out_io);
}

static const img_plugin_desc plugin_desc = {
    IMG_PLUGIN_ABI_VERSION,
    (uint32_t)sizeof(img_plugin_desc),
    extensions,
    1U,
    0U,
    plugin_open
};

IMG_PLUGIN_ENTRY const img_plugin_desc* yumedisk_img_plugin_entry(void)
{
    return &plugin_desc;
}
