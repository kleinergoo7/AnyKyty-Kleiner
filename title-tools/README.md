# Title run tools

Harness utilities to prepare, launch, and monitor a dumped PS5 title with
AnyKyty from the build rootfs environment. Title-specific verification
notes and evidence are kept in private storage and are not part of this
repository; see `evidence/README.md` for the hash-anchored provenance
record.

- `tools/launch_game.py` — launch a title profile.
- `tools/run_session.py` — timed session runner with fault monitoring.
- `tools/prepare_game.py` — prepare a profile/run directory.
- `tools/apply_preset.py` — apply run presets.
- `tools/enter_env.sh` — enter the build rootfs (builds only).
