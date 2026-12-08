# Winelib export table for the pkgstream C ABI.
#
# Winelib DLLs need a .spec (or .def) file; __declspec(dllexport) is ignored
# by winegcc.  Arguments are space-separated: str = char*, ptr = void*,
# long = pointer-sized integer, int64 = 64-bit integer.
@ cdecl pkg_stream_open(str)
@ cdecl pkg_stream_lookup(str ptr ptr ptr)
@ cdecl pkg_stream_read(long int64 ptr int64)
@ cdecl pkg_stream_list(long ptr ptr)
@ cdecl pkg_stream_list_path(str ptr ptr)
@ cdecl pkg_stream_name_matches(str str)
