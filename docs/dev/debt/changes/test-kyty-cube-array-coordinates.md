# kyty

## add Functional

- [Cube image sampling](../../../core/kyty/graphics/shader/recompiler/backend/spirv/spirvEmitterImage.cpp) uses a 2D-array view for cube faces. Exact point-sampled face-edge texel selection is unmeasured on RDNA2. At a linearly filtered face edge with seamless cube wrap enabled, the host samples only that array layer instead of the adjacent face. The sampler's `DisableCubeWrap` bit is not consulted. Closes when: synthetic point and linear edge tests verify both settings against RDNA2 behavior.
