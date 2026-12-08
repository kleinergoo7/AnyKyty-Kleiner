#!/usr/bin/env bash
# Run Linux tests. Mirrors manual-linux-tests.yml: launcher, pkgstream, CPU.
# Usage: test.sh [--build-dir DIR] [--all] (default: CPU-only)
set -euo pipefail
BUILD_DIR=build
ALL=0
while (($#)); do
  case "$1" in
    --build-dir) BUILD_DIR="$2"; shift 2 ;;
    --all) ALL=1; shift ;;
    *) echo "unknown option: $1" >&2; exit 2 ;;
  esac
done
export PATH="$HOME/.cargo/bin:$PATH"
cd launcher
if command -v cargo >/dev/null 2>&1; then
  ( cd .. && ./scripts/ci/build-rust-linux.sh )
  ( cd .. && cargo test --locked --manifest-path rust/anykyty-core/Cargo.toml )
else
  echo "cargo not found; skipping the shared Rust core tests and anykyty-tool" >&2
fi
python3 -m unittest discover -s tests -v 2>&1 | tee ../launcher-tests.log
cd ..
./build/pkgstream/pkgstream_cpu_test
if [ "$ALL" = "1" ]; then
  GPU_TESTS='^(kyty_shim_(packed_unorm_blend|compute_execution|wave64_cross_lane|empty_buffer_replay|empty_buffer_replay_off|depth_target_alias|frame_capture_round_trip|buffer_null_range|descriptor_tables_draw|image_heap_exhaustion|merged_hull_draw|tiler_shaders_gpu|compute_sampler_spill|compute_correlated_phi|mesh_per_primitive_block_draw|mesh_output_bounds_draw|mesh_lds_atomic_load_draw|atomic_divergent_barrier_gpu|mesh_lds_wgp_pad_draw|mesh_output_layer_windows_draw|mesh_output_layer_windows_draw_no_gpl|gpl_generated_module_lifetime_draw|image_write_back_alias|buffer_cache_pages|image_heap_layout_limits|stale_texture_binding|r8_image_atomic_or|compute_narrow_image_atomic|compute_narrow_image_atomic_subgroups|compute_narrow_image_atomic_ops))$'
  CPU_TESTS='^(kyty_shim_.*|guest_gpu_fault|guest_host_write_filter|guest_semaphore|guest_event_flag_clear_all_queue|agc_kyty_shaders|guest_clock_pause(_scaled)?)$'
  KNOWN_FAILURES='^kyty_shim_mirror_admission$'
  ctest --test-dir "$BUILD_DIR" -R "$CPU_TESTS" -E "$GPU_TESTS|$KNOWN_FAILURES" \
    --output-on-failure --timeout 300 --no-tests=error | tee ctest-cpu.log
fi
