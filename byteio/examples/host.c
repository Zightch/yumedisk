/* One provider and one consumer per process. Keep modules loaded until exit:
 * a Go c-shared library owns runtime threads even after demo_destroy. */
#include <byteio.h>
#include <stdio.h>
#ifdef _WIN32
#include <windows.h>
typedef HMODULE module;
#define load(path) LoadLibraryA(path)
#define symbol(lib, name) GetProcAddress(lib, name)
#else
#include <dlfcn.h>
typedef void* module;
#define load(path) dlopen(path, RTLD_NOW | RTLD_LOCAL)
#define symbol(lib, name) dlsym(lib, name)
#endif

typedef byteio* (*create_fn)(void);
typedef int (*use_fn)(byteio*);
typedef void (*destroy_fn)(byteio*);

int main(int argc, char** argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: %s provider consumer\n", argv[0]);
        return 2;
    }
    module provider = load(argv[1]);
    module consumer = load(argv[2]);
    if (!provider || !consumer) {
        fprintf(stderr, "cannot load %s\n", !provider ? argv[1] : argv[2]);
        return 2;
    }
    create_fn create = (create_fn)symbol(provider, "demo_create");
    destroy_fn destroy = (destroy_fn)symbol(provider, "demo_destroy");
    use_fn use = (use_fn)symbol(consumer, "demo_use");
    if (!create || !destroy || !use) return 2;
    byteio* io = create();
    if (!io) return 1;
    int result = byteio_is_valid(io) ? use(io) : 1;
    destroy(io);
    return result;
}
