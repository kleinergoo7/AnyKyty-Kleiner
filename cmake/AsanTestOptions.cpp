extern "C" const char* __asan_default_options() {
    return "protect_shadow_gap=0";
}
