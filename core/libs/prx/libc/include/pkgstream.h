#ifndef ANYKYTY_PKGSTREAM_H
#define ANYKYTY_PKGSTREAM_H

#include <stdint.h>
#include <stddef.h>

#if defined(_WIN32) && defined(PKGSTREAM_BUILD_DLL)
#define PKGSTREAM_API __declspec(dllexport)
#elif defined(_WIN32)
#define PKGSTREAM_API __declspec(dllimport)
#else
#define PKGSTREAM_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*pkg_stream_list_cb)(void* user, const char* name, int is_dir,
                                   uint32_t handle, uint64_t size);

PKGSTREAM_API int pkg_stream_open(const char* path);
PKGSTREAM_API int pkg_stream_lookup(const char* path, uint32_t* handle, int* is_dir, uint64_t* size);
PKGSTREAM_API uint64_t pkg_stream_read(uint32_t handle, uint64_t offset, void* buffer, uint64_t length);
PKGSTREAM_API int pkg_stream_list(uint32_t handle, pkg_stream_list_cb callback, void* user);
PKGSTREAM_API int pkg_stream_list_path(const char* path, pkg_stream_list_cb callback, void* user);
PKGSTREAM_API int pkg_stream_name_matches(const char* left, const char* right);

#ifdef __cplusplus
}
#endif

#endif
