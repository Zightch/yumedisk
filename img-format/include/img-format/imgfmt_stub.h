#ifndef IMGFMT_STUB_H
#define IMGFMT_STUB_H

#if defined(_WIN32)
    #if defined(IMGFMT_SHARED_BUILD)
        #define IMGFMT_API __declspec(dllexport)
    #elif defined(IMGFMT_SHARED_USE)
        #define IMGFMT_API __declspec(dllimport)
    #else
        #define IMGFMT_API
    #endif
#else
    #define IMGFMT_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

IMGFMT_API int imgfmt_placeholder(void);

#ifdef __cplusplus
}
#endif

#endif
