#ifndef ANYKYTY_PKGSTREAM_H
#define ANYKYTY_PKGSTREAM_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*pkg_stream_list_cb)(void* user, const char* name, int is_dir,
                                   uint32_t handle, uint64_t size);

int pkg_stream_open(const char* path);
int pkg_stream_lookup(const char* path, uint32_t* handle, int* is_dir, uint64_t* size);
uint64_t pkg_stream_read(uint32_t handle, uint64_t offset, void* buffer, uint64_t length);
int pkg_stream_list(uint32_t handle, pkg_stream_list_cb callback, void* user);
int pkg_stream_list_path(const char* path, pkg_stream_list_cb callback, void* user);
int pkg_stream_name_matches(const char* left, const char* right);

#ifdef __cplusplus
}
#endif

#endif
