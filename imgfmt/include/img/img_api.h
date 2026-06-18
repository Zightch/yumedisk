#ifndef IMG_PUBLIC_API_H
#define IMG_PUBLIC_API_H

#if defined(_WIN32)
    #if defined(IMGFMT_SHARED_BUILD)
        #define IMG_API __declspec(dllexport)
    #elif defined(IMGFMT_SHARED_USE)
        #define IMG_API __declspec(dllimport)
    #else
        #define IMG_API
    #endif
#else
    #define IMG_API
#endif

#endif
