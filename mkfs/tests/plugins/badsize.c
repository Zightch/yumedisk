#include <img/img_plugin.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static img_status bad_open(
    const img_open_request* request,
    img_instance* out_io,
    img_open_result* out_result)
{
    (void)out_io;
    (void)out_result;
    if ((request != NULL) && (request->path != NULL)) {
        size_t length = strlen(request->path);
        char* marker = (char*)malloc(length + 8U);

        if (marker != NULL) {
            FILE* file;

            memcpy(marker, request->path, length);
            memcpy(marker + length, ".opened", 8U);
            file = fopen(marker, "wb");
            if (file != NULL) {
                fputs("opened\n", file);
                fclose(file);
            }
            free(marker);
        }
    }
    return IMG_STATUS_NOT_IMPLEMENTED;
}

static const char* const BAD_EXTENSIONS[] = { ".mock" };

static const img_plugin_desc BAD_DESC = {
    IMG_PLUGIN_ABI_VERSION,
    (uint32_t)(sizeof(img_plugin_desc) - 4U),
    BAD_EXTENSIONS,
    1U,
    0U,
    bad_open
};

IMG_PLUGIN_ENTRY const img_plugin_desc* yumedisk_img_plugin_entry(void)
{
    return &BAD_DESC;
}
