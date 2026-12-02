# Profiling a run

Every run of the emulator profiles itself, frame by frame, and draws a flamegraph of where the time went. You do not have to set anything. A contributor who wants to work on performance starts from the folder of their own run.

## Where the files go

At start the emulator creates a folder named by the date and the time of the run, in `_FrameProfile` of its working directory (next to `_kyty.txt`, `_Shaders` and `_PipelineCache`, when those exist), and says so in the log:

```
[kyty-frame-profile] on: one line per flip in .../_FrameProfile/2026-12-02_10-00-00/frames.jsonl, GPU busy time on every frame and per operation on one frame in 30, partial lines every 2000 ms; flame.svg and report.md are rewritten in .../_FrameProfile/2026-12-02_10-00-00 every 30 s and at exit
```

| File | What it is | Written |
|---|---|---|
| `frames.jsonl` | One JSON line per flip, plus a `"partial":true` line every 2 s without a flip. The source of everything else | Continuously |
| `flame.svg` | The flamegraph of the whole run. Open it in a browser | Every 30 s and at exit |
| `frames.folded` | The same stacks as text (`path microseconds`), for `flamegraph.pl`, `inferno` or speedscope | Every 30 s and at exit |
| `report.md` | A short report: frame rate, frame time percentiles, stage shares, waits, counters, the worst frames | Every 30 s and at exit |
| `summary.json`, `report.md`, `frame-profile.txt` | The full report, from `python3 tools/frame-profile.py <folder>`. It overwrites the short `report.md` | On demand |

Neither Python nor any other tool is needed for `flame.svg`, `frames.folded` and the short `report.md`: the emulator writes them itself, at a clean exit and every 30 s while it runs, so a crash or a kill leaves files at most 30 s old. A file is written whole under a temporary name and then renamed, so a viewer never reads a half-written one. The numbers cover the whole run even when `frames.jsonl` has been rotated.

### Disk use

- `frames.jsonl` takes about 6 KB a frame. At 64 MiB it rotates to `frames.1.jsonl` and starts again, so a run keeps at most the last 64 to 128 MiB of lines.
- The emulator keeps the 10 newest run folders, this one included, and deletes the older ones when it starts. It also deletes the oldest ones past 2 GiB in all. A folder written to in the last minute is never deleted, so two emulators started in the same folder do not remove each other's run. Only folders named like `2026-12-02_10-00-00` are touched.
- `KYTY_FRAME_PROFILE_KEEP=<n>` keeps `n` runs; `0` keeps every run and sets no size limit.

### Turning it off or moving it

| Setting | Effect |
|---|---|
| `KYTY_FRAME_PROFILE=0` (or `off`, `false`, `no`, `none`) | No profile, no folder. The cost falls to one branch per stage |
| `KYTY_FRAME_PROFILE=<folder>` | Writes into that folder as it is: no date folder, no deletion, `frames.jsonl` rotating at 256 MiB |
| `KYTY_FRAME_PROFILE_GPU_EVERY=<n>` | Splits the GPU time by operation on one frame in `n` (30 by default); `0` turns GPU timestamps off. Every frame is still timed as a whole |
| `KYTY_FRAME_PROFILE_KEEP=<n>` | Run folders kept, see above |

The GPU detail is sampled on purpose: a timestamp after every command keeps the GPU from overlapping commands and can double the GPU time. The default timestamps a barrier or a render pass edge on one frame in 30, and only times the command buffers on the others.

## Opening the live window

The live window is not started with the emulator. Open it on the folder of a run, while the title runs or after it, from the repository root:

```sh
python3 tools/frame-live.py _FrameProfile/2026-12-02_10-00-00
python3 tools/frame-live.py _FrameProfile/2026-12-02_10-00-00 --pid <process id>
```

On Windows use `python tools/frame-live.py "C:\path\to\_FrameProfile\2026-12-02_10-00-00"`. It needs Python 3.9 or newer with Tkinter; `--pid` closes the window when the process ends. [The live window](THIRD_PARTY_KYTY.md#live-frame-profile-window) says what it shows.

## Reading `flame.svg`

Each box is a stage the emulator was in; the box above it is the stage it was called from. The bottom row is the thread kind: `execute`, `record`, `resolve`, `guest`, `submit_ahead`, `mirror`, `compile` or `other`. A box is as wide as the time spent in it, summed over every frame of the run; hover it for the name, the milliseconds and the share of the whole.

- The widths of different thread kinds are not additive: threads run in parallel, so the sum of the rows is more than the wall time. Compare a box with its own thread, not with another one.
- A box with nothing above it is time spent in that stage itself. A wide `execute;idle` is the GPU thread waiting for work, which is not a cost. A wide `execute;wait_gpu` means the CPU is waiting for the GPU: look at the GPU time in `report.md` before optimizing CPU code.
- The colors are only a hash of the name, so the same stage has the same color everywhere. They carry no meaning.
- Boxes narrower than a third of a pixel are not drawn. The text lists everything: open `frames.folded`.

For a view you can zoom and search, open `frames.folded` in speedscope, or run `flamegraph.pl` or `inferno-flamegraph` on it. `tools/frame-profile.py` uses one of those when it is installed and its own drawing when not.

## Reading `report.md`

```
rendering: no skipped operations or null images observed; image correctness is not checked
frame profile of 2026-12-02_10-00-00: 3600 frames in 61.2 s (58.8 fps)
wall_ms mean 17.0 p50 16.7 p90 18.1 p99 24.3 max 91.2
gpu busy ms: 120 frames, mean 11.2, p50 11.0, max 14.9
stage shares of wall time (flipping thread):
  ...
```

- **rendering** is the first line on purpose. `failed` means operations were skipped or images were null: a frame rate then does not measure a working render. The report never says the image is right.
- **wall_ms** is the time between two flips. `p99` and `max` find stutter that the mean hides.
- **gpu busy ms** is the time the GPU worked, on the frames that were timed. If it is close to `wall_ms`, the GPU is the limit; if it is far below, the CPU is.
- **stage shares** is where the flipping thread spent the wall time. The stages are listed below.
- **named waits** are the stages that are waiting, not working.
- **worst frames** gives the frame number and the stage that dominated it. Find the same number in `frames.jsonl` for the full detail.
- The full report from `tools/frame-profile.py` adds the waits by thread and by context, why each submit left, the costliest shaders, the null images with their formats and the pipeline compiles after startup.

## The main stages

A stage is time on one thread. Stages nest: a `tables` stage inside `prepare_bindings` inside `dispatch`.

| Stage | What the thread is doing |
|---|---|
| `idle` | Waiting for work: not a cost |
| `draw`, `dispatch`, `callback` | Running a guest draw, compute dispatch or host callback; its children say where |
| `pipeline_lookup` | Finding the host pipeline for a draw or dispatch |
| `compile_wait` | Blocked until a pipeline is compiled. Any time here is a stutter |
| `prepare_bindings`, `tables` | Resolving the shader's resources and the slots of its bindless tables |
| `bind_images`, `bind_buffers`, `image_heap` | Binding images and buffers; rebinding the bindless image heap |
| `commit`, `descriptor_writes`, `reset_bindings` | Writing and committing the descriptor sets |
| `barriers` | Recording pipeline barriers |
| `flush`, `submit`, `replay` | Closing a command buffer, handing it over, replaying the recorded commands into Vulkan |
| `queue_lock`, `vk_submit` | Waiting for the queue lock, then inside `vkQueueSubmit` |
| `wait_gpu` | Waiting for the GPU to finish a submission. The CPU is ahead of the GPU |
| `wait_ops`, `wait_copies`, `wait_mirror` | Waiting for priority operations, host copies or the guest memory mirror |
| `wait_label`, `wait_flip` | The guest waiting for a label the GPU writes, or for a free flip slot |
| `readback` | Reading GPU memory back for the CPU. Often followed by a `wait_gpu` |
| `label`, `flip`, `sync`, `query`, `eop` | Handling the guest's labels, flips, synchronization, queries and end-of-pipe writes |
| `writeback`, `upload`, `stream`, `evict`, `unmap`, `fault`, `guest_flush` | Moving data between guest and host memory, evicting it, and page fault handling |
| `mirror`, `parse`, `resolve` | The mirror thread, the parse of guest command buffers and the resolve thread |

A wait that happens inside one of the context stages (`readback`, `label`, `flip`, `sync`, `query`, `eop`, `writeback`, `fault`, `unmap`, `evict`, `upload`, `stream`, `guest_flush`, `mirror`) is counted under that context in the waits of the full report: a `wait_gpu` in `readback` is a CPU readback of something the GPU had not finished.

## What it costs

Measured by `kyty_shim_frame_profile_report_tests <scratch folder> bench`, a CPU-only micro-benchmark (no title, no GPU) on a Ryzen 9 7950X3D with other builds running, three runs:

| Item | Off (`KYTY_FRAME_PROFILE=0`) | On |
|---|---|---|
| One stage (`KYTY_FRAME_STAGE`, enter and leave) | 0.2 ns | 15 ns |
| One counter increment | 0.2 to 0.3 ns | 1.4 to 1.9 ns |
| One draw or dispatch operation record | | 23 to 26 ns |
| End of a frame (`EndFrame`, 13 threads attached) | 0 | 9 to 18 µs median, 12 to 21 µs mean |
| Writer thread (formats the line, updates the report), on another core | 0 | 89 to 124 µs a frame |
| Writing `flame.svg`, `frames.folded` and `report.md` (288 stacks, 20,000 frames) | 0 | 0.7 to 1.3 ms, every 30 s |

The game's own threads pay for the stages and the counters they pass through, and the thread that flips pays for `EndFrame`. With about 12 stages and 8 counters per draw or dispatch (an estimate from the code, not a count), a frame costs about `15 µs + 0.2 µs × operations`:

| Draws and dispatches in a frame | Cost on the game's threads | Share of a 16 ms frame |
|---|---|---|
| 100 | 35 µs | 0.2 % |
| 300 | 75 µs | 0.5 % |
| 600 | 135 µs | 0.8 % |
| 880 | 190 µs | 1.2 % |

The limit of 1 % (160 µs) is about 725 operations a frame. Recent runs of a heavy title counted 100 to 450 draws and 135 to 425 dispatches a frame, with the heaviest frames at about 880 operations in all. The writer thread's 0.1 ms a frame is on another core and does not delay the game, but it is CPU: on a machine with no spare core it counts too. Idle, the writer wakes every 5 ms and takes about 1 % of a core. The file takes about 3 to 6 KB a frame. If the cost matters to you, `KYTY_FRAME_PROFILE=0` removes all of it.

## Sharing a run in an issue

1. Say what you ran (the build, the host, the GPU) and what you saw. Do not name the title; say "a title".
2. Attach `report.md` and `flame.svg` from the run folder. They hold stage names, times and counters, no path and no user name. GitHub shows an attached `.svg` only as a download: open it in a browser.
3. If asked for more, zip the folder: `frames.jsonl` compresses to about a tenth of its size. It holds shader hashes, memory sizes and the causes of skipped operations, no file paths. Read the log line at the top of the run before you share, as you would any log.
4. Run `python3 tools/frame-profile.py <folder>` first if you can: its `report.md` is the full one.

To compare two runs, compare their `report.md` and look at the same stage in both flamegraphs. A different scene gives a different profile: say which scene both runs reached. See [performance bisect](PERFORMANCE_BISECT.md) for how to attribute a change to a commit.
