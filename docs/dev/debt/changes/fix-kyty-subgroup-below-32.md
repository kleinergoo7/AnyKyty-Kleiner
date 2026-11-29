# kyty

## add Functional

- [Subgroup width below 32](../../../core/kyty/graphics/shader/recompiler/ShaderRecompiler.cpp) refuses shaders that need wave32 or wave64 lane semantics when the host subgroup is smaller than 32. The recompiler does not combine smaller host subgroups into a guest wave. Closes when: wave32 and wave64 lane operations are implemented across smaller host subgroups and verified against the console.
