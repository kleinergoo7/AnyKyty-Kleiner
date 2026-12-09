# kyty

## add Functional

- [Table textures over unbacked PRT pages](../../../core/kyty/graphics/host_gpu/renderer/pipeline/descriptors.cpp) (kyty) - a texture resolved from a resource table is sampled when every page it covers is direct-backed or an unbacked AMM PRT page, which reads as zero. Only Windows records `DoMapZero_nid_no_patch` pages as zero pages in the AGC driver's backing table, so on Linux a table texture that covers one still binds as a null image and samples black. Closes when: Linux records zero pages too and a table texture over them is tested there
