# kyty

## add Functional

- [Subgroup width below 32](../../../core/kyty/graphics/shader/recompiler/ShaderRecompiler.cpp) refuses shaders with live subgroup operations when the host subgroup is smaller than 32. This conservatively includes quad operations: their guest-to-host pixel lane mapping has not been verified on narrow subgroups. The recompiler does not combine smaller host subgroups into a guest wave. Closes when: wave32 and wave64 lane operations are implemented across smaller host subgroups, quad behavior is verified on narrow hosts, and both match the console.
