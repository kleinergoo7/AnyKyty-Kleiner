<div align="center">

# AnyKyty

**PS5 games as native Linux and Windows programs, with the Kyty graphics core on Vulkan.**

[![CI](https://img.shields.io/github/actions/workflow/status/simnJS/AnyPS5/anykyty.yml?branch=AnyKyty&label=CI&logo=githubactions&logoColor=white)](https://github.com/simnJS/AnyPS5/actions/workflows/anykyty.yml)
[![Licence: GPL-2.0](https://img.shields.io/badge/licence-GPL--2.0-blue)](LICENSE)
[![Platforms: Linux, Windows](https://img.shields.io/badge/platforms-Linux%20%7C%20Windows-0a7bbb)](https://github.com/simnJS/AnyPS5/blob/AnyKyty/docs/dev/START_HERE.md#build)
[![GPUs: NVIDIA, AMD](https://img.shields.io/badge/GPUs-NVIDIA%20%7C%20AMD-555555)](https://github.com/simnJS/AnyPS5/blob/AnyKyty/README.md#status)
[![Good first issues](https://img.shields.io/github/issues/simnJS/AnyPS5/good%20first%20issue?label=good%20first%20issues&color=7057ff)](https://github.com/simnJS/AnyPS5/issues?q=is%3Aissue+is%3Aopen+label%3A%22good+first+issue%22)
[![Discussions](https://img.shields.io/github/discussions/simnJS/AnyPS5?label=discussions)](https://github.com/simnJS/AnyPS5/discussions)
[![Managed with HangarAI](https://img.shields.io/badge/managed%20with-HangarAI-7aa2f7?labelColor=14151d&logo=data:image/svg%2bxml;base64,77u/PHN2ZyB4bWxucz0iaHR0cDovL3d3dy53My5vcmcvMjAwMC9zdmciIHZpZXdCb3g9IjAgMCAxMDI0IDEwMjQiIHdpZHRoPSIxMDI0IiBoZWlnaHQ9IjEwMjQiIHJvbGU9ImltZyIgYXJpYS1sYWJlbD0iSGFuZ2FyQUkiPgogIDxkZWZzPgogICAgPGxpbmVhckdyYWRpZW50IGlkPSJ0aWxlIiB4MT0iMCIgeTE9IjAiIHgyPSIwLjQyIiB5Mj0iMSI+CiAgICAgIDxzdG9wIG9mZnNldD0iMCIgc3RvcC1jb2xvcj0iIzI0MjczOSIgLz4KICAgICAgPHN0b3Agb2Zmc2V0PSIxIiBzdG9wLWNvbG9yPSIjMTQxNTFkIiAvPgogICAgPC9saW5lYXJHcmFkaWVudD4KICA8L2RlZnM+CiAgPHJlY3Qgd2lkdGg9IjEwMjQiIGhlaWdodD0iMTAyNCIgZmlsbD0idXJsKCN0aWxlKSIgLz4KICA8cmVjdCB4PSIyMDAiIHk9IjIwMCIgd2lkdGg9IjI2MCIgaGVpZ2h0PSI2MjQiIGZpbGw9IiM3YWEyZjciIC8+CiAgPHJlY3QgeD0iNTM4IiB5PSIyMDAiIHdpZHRoPSIyODYiIGhlaWdodD0iMjYwIiBmaWxsPSIjYzBjYWY1IiAvPgogIDxyZWN0IHg9IjUzOCIgeT0iNTM4IiB3aWR0aD0iMjg2IiBoZWlnaHQ9IjI4NiIgZmlsbD0iI2MwY2FmNSIgLz4KPC9zdmc+Cg==)](https://hangarai.dev)

**[Start here](https://github.com/simnJS/AnyPS5/blob/AnyKyty/docs/dev/START_HERE.md)** · **[Roadmap](https://github.com/simnJS/AnyPS5/issues?q=is%3Aissue+is%3Aopen+in%3Atitle+%22Start+here%22)** · **[Test a game](https://github.com/simnJS/AnyPS5/issues/141)** · **[Architecture v2](https://github.com/simnJS/AnyPS5/issues/168)**

</div>

AnyKyty takes a PS5 game you dumped yourself and turns it into a program your PC runs directly: no emulator, no virtual machine. The [AnyPS5](https://github.com/boykopovar/AnyPS5) [relinker](https://github.com/simnJS/AnyPS5/tree/AnyKyty/core/relinker) converts the game once, AnyPS5's [system libraries](https://github.com/simnJS/AnyPS5/tree/AnyKyty/core/libs/prx) answer its calls, and the Kyty graphics core turns its GPU work into Vulkan. It is young and experimental, built from source, and moving fast.

## Launcher

<p><img src="docs/images/launcher-library.png" alt="AnyKyty Launcher library with a fake title" width="680"></p>

<p><img src="docs/images/launcher-shaders.png" alt="Shader preparation: one progress bar and four plain phases while the shaders compile" width="680"></p>

## Build and run

Use CMake 3.28+, Ninja, a C++20 compiler, and Qt 6.4+ with Core, Gui, Widgets, and Network (and Test for the tests). On Windows, use an x64 Visual Studio developer shell and a Qt kit built with `-static -static-runtime`. Add `-DCMAKE_PREFIX_PATH=<Qt kit>` to the first command when Qt is outside CMake’s search path.

On Debian or Ubuntu, install the build dependencies first:

```sh
sudo apt-get install -y cmake ninja-build g++ qt6-base-dev qt6-base-dev-tools libgl-dev
```

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build
cmake --install build --prefix dist
```

Open `dist/anykyty-launcher.exe` on Windows or `dist/bin/anykyty-launcher` on Linux. On Linux, `cmake --install build --prefix ~/.local` puts the launcher in `~/.local/bin` and adds it, with its icon, to the application menu.

## First run

The first start asks for two folders:

- the **AnyKyty build folder**, the one you built AnyKyty in. The launcher reads the source checkout from its `CMakeCache.txt`, and finds the relinker, the runtime libraries and the precook tools from there;
- the **game folder**, the folder of the converted title. The launcher finds the executable in it, the data folder `app0`, and the title ID and version in `app0/sce_sys`.

Everything else has a default that Runtime setup and Edit game can change. The launcher keeps its library in `~/.local/share/AnyKyty/Launcher` on Linux (`$XDG_DATA_HOME` is honoured) and in `%LOCALAPPDATA%\AnyKyty\Launcher` on Windows; `--data-dir` or `ANYKYTY_LAUNCHER_HOME` choose another folder.

On the Library page, the **Play** menu includes **Play with live profiler**, which sets `KYTY_FRAME_PROFILE` to a timestamped folder under `_FrameProfile` and opens `tools/frame-live.py` (requires Python 3 with Tkinter).

Open **Runtime → Runtime source…** to manage the source checkout. **Job log** in the status bar opens the latest launcher job's output.

## Shader preparation

Select a game in the library and choose **Shader preparation** to run its precook. **Back to game** returns to the game's details. The preparation view shows the status, progress and current action for that game. The precook itself is described in [docs/user/PRECOOK.md](https://github.com/simnJS/AnyPS5/blob/AnyKyty/docs/user/PRECOOK.md).

- one status line and one progress bar for the whole job, for example "Preparing shaders · 87 %", "About 10 min left" and "Started at 19:10 · 33 min so far". The bar weighs each step by its usual share of the time (compiling is about three quarters of it), so it moves steadily; when it is done, "Ready. The game will start with no shader compilation.";
- four phases, each with its state (done, working, waiting, paused or failed) and one line in plain words: **Getting ready**, **Finding the game's shaders** ("16 040 shaders found"), **Compiling them for your graphics card** ("26 339 of 29 964") and **Checking in game** ("Play once: the launcher checks that nothing compiles", then "No compilation in game" or how many shaders still compiled). A driver crash that was recovered shows as a note under the compiling phase, for example "1 shader skipped after a driver crash";
- one main button that follows the situation: **Prepare shaders**, **Pause**, **Resume**, **Try again** or **Play**. A pause is never lost: Resume continues where it stopped, and the page says "Paused at 64 %".

<p><img src="docs/images/launcher-shaders-done.png" alt="Shader preparation finished: Ready, with Play as the main button" width="680"></p>

**Show details** opens the advanced view, and the launcher remembers the choice. The status card stays at the top, the four phases give way to one panel with three tabs, and the **Options** menu includes **Open store**:

- **Steps**: the nine steps of the precook, each with its state (pending, running, done, failed or skipped), its time and what it found, with the count and the time left of the compile step. A click on a step picks its log; a double-click opens it;
- **Log**: the log of the running step, or of the step picked. It leaves out the `precook-progress` lines, which feed the progress bar and stay in the log file; **Copy log** and **Open log file** give the full text;
- **Info**: the stem, the stamp, the store, the game folder and the effect bundle, and for a run started elsewhere, its pid.

The page never scrolls, from its default size down to a 1024 × 700 window, in the simple view as in the advanced one. Long texts end with "…" and show in full in a tooltip, and the log, which wraps its lines, is the only part that scrolls, inside itself.

<p><img src="docs/images/launcher-shaders-advanced.png" alt="The advanced view: the status card and the Steps tab with the nine steps, with fake data" width="680"></p>

<p><img src="docs/images/launcher-shaders-advanced-1024.png" alt="The same advanced view in a 1024 by 700 window, with no scrollbar" width="580"></p>

| Step | What the launcher runs | Skipped when |
|---|---|---|
| 1. Build the precook tool and read the stamp | `tools/precache/build-precache <build> <store>/precache-tool`, then `cache_store.py stamp <build>` | the tool is newer than the build and holds the same stamp header |
| 2. Name the title | nothing: the stem is `<TITLE_ID>_<APP_VER>` | never |
| 3. Collect what to precook | `precache inventory` (with `--auto-bindings`, `--program-recipes` and the effect bundle when there is one), `precache prepare`, `precache prepare-graphics` | the same data folder and executable were already scanned, and the tool did not change |
| 4. Fill the store | `cache_store.py init` for each manifest, and for the manifest of earlier play when the game folder has one; `status` | the store already holds those exact files |
| 5. Precook on the GPU | `cache_store.py prepare` for a new work folder, `driver-cache-env`, `signature`, then `kyty_precache` under `gdb` with `crash_gdb.py`, `nice` and `systemd-run --user --scope -p MemoryMax=…` | the same stamp was precooked with the same shared manifest |
| 6. Recover after a driver crash | on exit 139 with a `[precook-crash]` line: `cache_store.py refuse <hash>` and `drop <hash>`, then step 5 again | the driver did not crash |
| 7. Keep the result under the stamp | `cache_store.py import-stamp`, `index-binaries`, `status` | already kept for this stamp and manifest |
| 8. Start the title with it | `cache_store.py prepare <game>/_PipelineCache` | the game's cache already holds this stamp |
| 9. Check that nothing compiles in game | `tools/kyty_precook_audit.py <session log> --require-zero`, after the next session | no session is waiting to be checked: it shows the last result |

The store is `precook-store` in the game folder unless Edit game names another folder (step 5 needs up to 100 GB). The effect bundle is optional: name it in Edit game if the title has one. Without it, step 3 runs without `--graphics-bundle` and the graphics stages are built in game. When the game's `app0` is a folder of links into another folder, the scan reads that folder, because the inventory skips links.

- **Pause** stops the running step. During step 5 it sends one SIGTERM to `kyty_precache`, which finishes the compilations in flight, saves, and exits; never kill it harder. **Resume** then skips what is done and step 5 resumes where it stopped. A run that reaches its time limit (exit 124) resumes the same way. The last count of step 5 is kept in the store, so the paused page still shows how far it got.
- A driver crash is recovered without help: step 6 refuses the shader that `crash_gdb.py` named and step 5 resumes. Without `gdb` the crash cannot name the shader, and the step fails with what to do next.
- **Options → CPU steps only** (advanced view) runs steps 1 to 4, which need no GPU. **Options → Prepare shaders again** runs the steps once more when the page already says Ready, for example after a new AnyKyty build.
- After step 8, **Play** (the main button, or the Library page) starts the title with the precook's driver cache settings and `KYTY_RT_STATS=0`, without `DISPLAY` in a Wayland session. The first session runs with the compile audit on. When the title exits, the launcher merges the session into the store (`cache_store.py merge`, with `--recover` after a crash) and step 9 reports the pipeline compilations and the shader translations that happened in game. Without Wayland the title keeps `DISPLAY`, so it does not share the driver cache written by the precook; the step says so.
- The steps run on Linux. On Windows the page says so; use `tools/precache/precook_gui.py` there.

## Follow a precook started elsewhere

Every precook, whether the **Prepare shaders** button or `anykyty-agent cook` starts it, runs the same step runner and records itself in `$XDG_STATE_HOME/anykyty/precook/` (default `~/.local/state/anykyty/precook/`; `%LOCALAPPDATA%\AnyKyty\precook` on Windows):

- `<stem>.json` is rewritten atomically (temporary file, then rename) at every change and at least every 2 seconds. It holds the schema version, the stem, the stamp, the store, the pid, `started_at` and `updated_at` (milliseconds since the epoch), the nine steps (state, start, end, detail, path of the log), the progress (`done`, `total`, `unit`, `eta_seconds`, read from the `precook-progress` lines of `kyty_precache`; null when the tool gives none), `resume_progress` (`done` and `total` of the last step 5 count, kept while step 5 is not finished, so a paused run can show how far it got; null otherwise) and, once it ended, the result (`finished`, `failed` or `stopped`, with a message).
- `<stem>.logs/<n>-<step>.log` is the log of each step, a plain file you can `tail -f`.
- `<stem>.lock` keeps one run per stem. A second run is refused with the pid of the first, from the button as from the CLI.

The launcher watches that folder. A run is **active** when its pid is alive and `updated_at` is under 10 seconds old. The matching game's **Shader preparation** view shows it live, with a line saying where it comes from ("Started from a terminal" for `anykyty-agent cook`). The advanced view adds the steps, the log and "Started outside the launcher (pid N)". **Prepare shaders** stays off while it runs. **Pause** sends SIGTERM to that pid: the runner stops at a clean point (during step 5, `kyty_precache` finishes its compilations and saves), and **Resume** continues it later. A run started by another launcher window can only be paused from that window. A run whose pid died without an end shows as paused (the advanced view says "Interrupted at step n"), and **Resume** continues it. Use `anykyty-agent status` to follow runs whose game is outside the library.

<p align="center"><img src="docs/images/launcher-follow.png" alt="A game's shader preparation following a precook started from a terminal by anykyty-agent, with fake data" width="680"></p>

## Agent commands

`cook`, `status` and `stop` do not need the launcher window. The other commands talk to the open launcher; use `--data-dir` when working with a separate profile. Run them from the directory containing the agent, using `./anykyty-agent` on Linux or `.\anykyty-agent.exe` in PowerShell.

```text
./anykyty-agent cook GAME_ID                  # the nine steps of a library game, with their live log
./anykyty-agent cook --build ~/AnyKyty/build --game ~/Games/a-title
./anykyty-agent cook --build B --game G --app0 G/app0 --store S --bundle FILE --title ID --version V
./anykyty-agent cook GAME_ID --cpu-only       # steps 1 to 4, no GPU
./anykyty-agent cook GAME_ID --seconds 28800 --no-log --detach
./anykyty-agent status [--all]                # active and last runs, steps and progress
./anykyty-agent stop [STEM]                   # SIGTERM at a clean point; cook again to resume
./anykyty-agent games
./anykyty-agent prepare GAME_ID
./anykyty-agent launch GAME_ID
./anykyty-agent recent-log
./anykyty-agent close-game
./anykyty-agent launcher-status
```

`cook` reads nothing from the launcher's saved settings except the game you name with `GAME_ID`; every path can be given on the command line, and an option overrides the library. Without `GAME_ID`, `--build` and `--game` are enough: the checkout, the executable, the data folder (`app0` in the game folder), the title ID and the version are found as in the launcher, and the store is `precook-store` in the game folder. `cook` prints each step when it starts and when it ends, with its time and result, and the log of the running step unless `--no-log`. Exit codes: 0 done, 1 failed, 2 wrong usage, 3 stopped (run it again to resume), 4 another run of the same title is active. SIGTERM and SIGINT stop it at a clean point like **Pause** does; send them once.

## Network and privacy

The launcher sends nothing over the network unless you turn on **Check for launcher updates at startup** in Launcher setup; it is off by default. When on, it sends one HTTPS GET request for the launcher's `VERSION` file on GitHub at each start, with these headers and no others: `Accept: text/plain`, `Accept-Encoding`, `Accept-Language: en-US`, `Cache-Control: no-cache`, `Pragma: no-cache`, `User-Agent: Mozilla/5.0`. GitHub sees your IP address. The launcher has no telemetry: the progress it shows is read from the logs of the processes it starts, on your PC. Clone, Check upstream and Fast-forward run `git` against the AnyKyty repository only when you press them.

## Linux notes

- Sparse Btrfs archives (`.tar`) open only on Windows. On Linux, mount the image yourself and choose **Mounted external App0 folder** in Edit game.
- **Build runtime** configures with `gcc` and `g++`, as [BUILD.md](https://github.com/simnJS/AnyPS5/blob/AnyKyty/docs/dev/BUILD.md) does.
- The precook needs `python3` (3.11 or newer), `gdb` to recover from driver crashes, and `systemd-run` for its memory ceiling; without `systemd-run` it runs without a ceiling and says so.
