# kyty

## add Functional

- [Mesh output layer window splitting](../../../core/kyty/graphics/host_gpu/renderer/renderDraw.cpp) (Kyty) - splitting layered mesh draws whose render-target layer count exceeds `maxMeshOutputLayers` supports color-only render targets and side-effect-free mesh shaders (no device-address writes, GDS use, or writable buffer/image descriptors). Layered mesh draws that bind a depth/stencil attachment or write memory from the mesh stage exit rather than silently duplicating side effects or wrapping layers. Console behavior is unmeasured.
