# Documentation index

Project documentation, organized by audience. Build and user guides live at
the top level; development plans and engineering notes live under `dev/`.

## Users

- [Quick start](QUICKSTART.md) — run a dumped title from source builds.
- [Building from source](BUILDING.md) — toolchains and build commands.
- [Compatibility](COMPATIBILITY.md) — known-working titles/GPUs and limits.
- [Known issues](KNOWN_ISSUES.md) — current limitations (read the performance
  notes: frame-cadence figures are not sustained gameplay claims).
- [Release notes](RELEASE_NOTES.md)
- [Settings](dev/ANYKYTY_SETTINGS.md)

## Developers

- [Architecture](dev/ARCHITECTURE.md) — system overview.
- [Build guide (developer)](dev/BUILD.md) and [environment](dev/ENVIRONMENT.md)
- [Profiling](dev/PROFILING.md) · [Tracing](dev/TRACING.md) · [Testing](dev/GAME_TESTING.md)
- [Toolchains](dev/TOOLCHAINS.md) · [PGO](dev/KYTY_PGO.md) · [Local CI](dev/LOCAL_CI.md)
- [Native backend plan](dev/NATIVE_BACKEND_PLAN.md) — experimental backend roadmap (authoritative plan).
- [Frozen modernization roadmap](dev/frozen/MODERNIZATION_PLAN_v3.1.md) — historical reference.
- Engineering notes: `dev/experimental/` (backend integration, validation protocol, resolution).

## Notes on scope

Detailed reverse-engineering research and title-specific evidence are kept in
private storage and are not part of this repository. Public docs use neutral
terminology; performance figures always state what was measured (scene,
resolution, cache state) at the point of display.
