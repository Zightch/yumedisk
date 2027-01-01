#ifndef YUMEDISK_PLUGIN_SYNC_H
#define YUMEDISK_PLUGIN_SYNC_H

/* Per-instance lock for plugin ByteIO callbacks. BackendRust may overlap a
 * copied read with a commit write (and callers may call the public ByteIO
 * concurrently); the provider owns this synchronization. */

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
typedef SRWLOCK img_plugin_lock;
static inline void img_plugin_lock_init(img_plugin_lock* lock)
{
    InitializeSRWLock(lock);
}
static inline void img_plugin_lock_destroy(img_plugin_lock* lock)
{
    (void)lock;
}
static inline void img_plugin_lock_acquire(img_plugin_lock* lock)
{
    AcquireSRWLockExclusive(lock);
}
static inline void img_plugin_lock_release(img_plugin_lock* lock)
{
    ReleaseSRWLockExclusive(lock);
}
#else
#include <pthread.h>
typedef pthread_mutex_t img_plugin_lock;
static inline void img_plugin_lock_init(img_plugin_lock* lock)
{
    (void)pthread_mutex_init(lock, NULL);
}
static inline void img_plugin_lock_destroy(img_plugin_lock* lock)
{
    (void)pthread_mutex_destroy(lock);
}
static inline void img_plugin_lock_acquire(img_plugin_lock* lock)
{
    (void)pthread_mutex_lock(lock);
}
static inline void img_plugin_lock_release(img_plugin_lock* lock)
{
    (void)pthread_mutex_unlock(lock);
}
#endif

#endif
