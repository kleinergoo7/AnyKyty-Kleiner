# libSceFreeTypeOt

## add Silent stubs

- [FT_Trace_Get_Count](../../../core/libs/prx/libSceFreeTypeOt/Export.cpp) (libSceFreeTypeOt) - returns 0 without reading arguments (`FT_Trace_Get_Count_nid_no_patch`, NID `08-mhD-AAds`), and sibling `FT_Trace_Get_Name` (`64XMq6sDxUo`) returns null, matching firmware 13.60 `libSceFreeTypeOt.sprx` (`xor eax,eax; ret` at `0x10410` and `0x10420`) with retail tracing disabled. Parameter signatures follow public FreeType rather than independent console probing. Closes when: console execution confirms the arguments and tracing behavior across firmware versions.
- [sceFreeTypeOtLibrarySetLcdFilter and sceFreeTypeOtLibrarySetLcdFilterWeights](../../../core/libs/prx/libSceFreeTypeOt/Export.cpp) (libSceFreeTypeOt) - both return 7 (`FT_Err_Unimplemented_Feature`) without reading arguments or mutating memory, matching firmware 13.42 disassembly (`mov $0x7,%eax; ret` at `0x115a0` and `0x11590`) and PS5 Pro firmware 13.60 payload execution. Their parameterless `int` declarations claim only the 32-bit return. Closes when: console parameter prototypes are verified.

# libScePngParser

## add Silent stubs

- [libScePngParserUnknown_0Imz9zU_minus_Wgk_nid_no_patch and libScePngParserUnknown_5XfcHLzGE6E_nid_no_patch](../../../core/libs/prx/libScePngParser/Export.cpp) (libScePngParser) - NIDs `0Imz9zU-Wgk` and `5XfcHLzGE6E` unconditionally return error codes `0x809D4019` and `0x809D4054` without reading arguments or mutating state, matching firmware 13.42 `libScePngParser.sprx` disassembly rather than returning silent success. Names and parameter prototypes remain unverified. Closes when: measured on a console and names and parameter prototypes are recovered.
