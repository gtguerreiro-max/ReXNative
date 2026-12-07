# Debugging a game

Every tool here is in the renderer or in `scripts\`, the same for every game, and prints little:
a path, a short list, only what differs. Start a game once with `scripts\live.ps1 start`, drive
it to the problem, and ask it questions; nothing needs a restart but a rebuild.

**First, the game stock.** Investigate with `live.ps1 start -Stock` (and `play -Stock`): the game
as it comes, without what a player's settings may put on top of the emulation, DLSS 5 and its
look, the upscaler, the resolution scale, frame generation, forced anisotropy, HDR output and
pixel constant overrides (`scripts\stock_flags.txt`). Its settings file often has them on (Forza
Horizon's: DLSS 5's cinematic look, a 2x resolution scale), and then a picture is not the
emulation's to judge: DLSS 5 changes the look and does not give the same image twice, so a
before/after or a comparison with the classic renderer or the console measures the extras. Turn
one back on (`-Extra` after `-Stock`) only when the fault is in it, or shows only with it. Not
the same as `control "renderer stock"`, which hands the frames to the classic renderer. The
ReXNative Manager's tests run stock too.

## Which tool

| The symptom | The tool | What it answers |
|---|---|---|
| Something is drawn wrong and stays wrong | `live.ps1 capture`, then `rdoc.ps1 summary`, `history`, `inputs` | which pass and draw made the pixel, with what |
| A flicker of a frame or two, now and then | a snapshot right after it, then `python scripts\triage.py <snapshot>` | the glitch frames of the seconds before, where they are, and what the renderer counted there (draws skipped while their pipelines compiled, textures missing...) |
| It is wrong only now and then, or only in motion | `live.ps1 record 4`, then `live.ps1 play` | the same frames again, every time: wrong in the replay too, the data or the drawing is wrong; right in the replay, the timing or the renderer's leftover state is |
| Right in the replay, wrong in the game | `live.ps1 record 1` at the fault, `live.ps1 play`, `live.ps1 compare` | the first resolve of that frame that differs between the game and its replay: the pass the leftover state is in |
| A texture looks wrong | `live.ps1 audit` | the textures whose guest memory changed unseen, and the ones whose GPU copy is not guest memory's |
| Wrong after other screens, right when entered at once | `live.ps1 idle` | whether a resolved image left by an earlier screen is in it: dropped live, the fault goes |
| Which pass goes wrong first | `live.ps1 start -Oracle`, `live.ps1 oracle` | the first resolve that differs from the Xenos plugin's, same frame |
| Is ReXGlue's renderer right itself | `xenia.ps1 start`, `shot`, `capture` | Xenia Canary at the same spot |
| A renderer change broke a game, or fixed one | `live.ps1 play <trace> -Extra "--rexnative_trace_play_loops=2 --rexnative_trace_play_dump=true"` | the trace's frames as images, before and after, without playing |
| Which draw | `live.ps1 debug "<mask> 0 <from> <to>"`, `snap`, `drawlog` | skip a range of draws, the targets after a draw, a frame's draws as text |
| The renderer faulted | the log's `the fault was caught` line | the address read and the code's offset in the executable (its `.map`) |
| A device removed, a validation error | `--rexnative_dred`, `--rexnative_d3d12_debug` with `--gpu.d3d12.debug=true` | the driver's and the debug layer's account |
| The game crashed and only its log is left (a player's, the Deck's) | `python scripts\crash_card.py <log>` | the crash report, the errors of the seconds before it told once each, and a class (a missing function, the GPU, a drive not mounted, a null read) |
| Functions missing in a log | `python -m rexnative project <work> --functions-from <log>` | each address becomes a hint, then codegen and the build run again, without running the game |

## RenderDoc

`live.ps1 start -RenderDoc` makes the renderer load RenderDoc itself
(`--rexnative_renderdoc=auto`: `REXNATIVE_RENDERDOC`, the newest `RenderDoc*` in a `Tools` folder
at the root of a drive, or RenderDoc's installed folder): no launcher, no environment, and only
the renderer's device is captured, not the Xenos plugin's. A game started from RenderDoc works as
well. Then:

- `live.ps1 capture 3` takes the next three guest frames, a capture each, whole (from one Swap
  to the next frame's last Present), named `<live>\rdoc\<game>-f<frame>.rdc` and listed in
  `captures.txt`. The key F6 (`bind_renderdoc`) does it from the keyboard
  (`rexnative.renderdoc_burst` frames), `--rexnative_renderdoc_frame=N` at guest frame N of a
  scripted run, and `--rexnative_renderdoc_on_mark` with every mark (F12, `capture.request`),
  so the renderer's own PNGs and the capture show the same moment.
- `rdoc.ps1 summary <capture>` prints the frame in a few lines: each pass with its render
  targets (EDRAM base, format, MSAA) and its draws (`d12-d340 e2210-9120`), each clear, each
  resolve with its source rectangle and destination address, the Swap. `draws -Event <pass>`
  lists a pass's draws (`d57 prim 4 n 1236 vs 6160EBE04B693B5E ps 804E2F1E4E062B9A`), and
  `find -Text <hash or address>` the events named with it. A draw's `d<index>` is its index in
  the frame, the one `draw-debug.txt`'s skip range and the draw log use, and its shader hashes are
  the ones `snap` and the shader dumps take.
- Resources are named: `tex 1A2B3000 k_DXT4_5 512x512x1 mips 10 tiled` (guest address, format,
  size), `rt @0 color k_8_8_8_8 1280x720 x2` (EDRAM base), `resolved 1954F000 ...`, `guest
  physical memory (shared memory)`.
- The older queries work from an event number: `history -X -Y` (which draws touched a pixel and
  what failed), `inputs -Event` (a draw's textures as PNG), `mesh`, `disasm`, `cbuffers`,
  `state`, `save`, `pick`, `debug` (the pixel shader stepped), `buffer -Offset -Size` (the
  renderer's copy of guest memory).

A capture replays the frame's commands one after the other, with the data the renderer meant to
give the GPU. A fault that depends on when the CPU and the GPU ran (it goes away with
`--rexnative_gpu_serialize=true` or without the render thread) is not in it: the capture looks
right while the game looks wrong. That alone says the commands are right and their timing is not.
Delete the captures after use: each holds every texture the frame read and the renderer's copy
of guest memory (3.4 GB for a frame of a Blur race, 18 s for two).

RenderDoc slows a game while it is loaded (it stands between the renderer and every D3D12 call:
a Blur race went from 33 to 60 ms a frame), so start with `-RenderDoc` to capture, not to play.
The events are recorded only in the frames captured.

`--rexnative_markers` records the same events and names without RenderDoc, for PIX and for the
debug layer's messages. [NOTES.md](NOTES.md#recorded-command-buffers) shows how Iron Brigade's
missing scenery was found with a capture.

## Frame traces: the frames again, without the game

A recompiled game has no save state (its state is on native stacks and in kernel objects), but
the renderer's side of a frame can be recorded whole, as Xenia records a GPU trace.
`live.ps1 record 4` writes the next four frames to `<live>\trace\<game>-f<frame>.rxt`: every
draw, clear, resolve and Swap as the hooks decoded it, the register writes between them, and the
guest memory the renderer read for them (vertices, indices, shader ucode, textures), each page
once per content. It needs the render thread (the default); the frames recorded run slower. Four frames of a Blur
race (9301 commands) took 2 s and 130 MB, 110 of them textures.

`live.ps1 play <trace.rxt>` starts the game's own executable (which has the renderer and the
game's layer) with `--rexnative_trace_play`: at the game's first Swap the game stops for good
and the trace's frames are drawn over and over, on one thread, the same every time. The played
trace is the live game for every other command: `frame`, `capture`, `debug`, `snap`, `drawlog`,
`control "set ..."`. So a fault seen once in a race is looked at for as long as it takes, and a
renderer change is checked in seconds:

    live.ps1 play <trace.rxt> -Extra "--rexnative_trace_play_loops=2 --rexnative_trace_play_dump=true"

plays the trace twice, captures every frame of the second time (`<live>\cap\f<index>-native.png`,
the index counted from the player's first frame) and exits; `--rexnative_trace_play_fps=0` plays
as fast as it goes (Blur's race trace: 16 s from the command to the four images, the game's
boot included; about 50 frames a second while it plays).

What a trace does not hold is what the GPU made before its first frame: the render targets, and
the resolves of earlier frames that were not written back to guest memory (the frame before's
reflection or exposure). The first time through, the first frame reads them empty; from the
second time on they are the last frame's, so look at a later time through, or record a frame or
two more than needed. A trace replays in a build whose command structures have the sizes it was
recorded with (the player says so otherwise: record it again).

A played trace also sorts a fault at once. The trace is what the game gave the renderer, and
the player starts with a renderer that has drawn nothing else. So a fault that shows in the
replay is in that data or in how the renderer draws it; one that never shows in the replay,
while the live game shows it, is either in the timing between the game, the render thread and
the GPU, or in what the renderer kept from earlier frames (a cached texture or resolved image,
a shared memory page taken as current, a pipeline). Blur's black patches (2026-11-20): four
frames recorded with the patches on the screen replayed clean, every time, so the game's draws,
registers, vertices and textures were right.

`live.ps1 compare` then finds where the two part. `record` also dumps the resolves of the
trace's first frame as the game drew it (`<live>\resolves`), and the player dumps the same frame
the third time through (`<live>\resolves-play`); `compare` sets them side by side, each resolve
against the one into the same destination, and prints only those apart (mean difference above
0.004, or `compare 0.02`), each with a PNG of both. Record one frame (`record 1`) at the fault.
The passes of a frame feed each other, so the first resolve listed is where the game's state
differs from a fresh renderer's, and when only the last one is listed the fault is in the final
pass's own inputs. Resolves of one texel (exposure, adapted over frames) differ by themselves.
Compare once the replay has settled: what a game adapts over frames (exposure) starts from
nothing in a replay, so `compare` waits for the third time through and a trace of one frame is
best compared again some seconds later (create `<live>\resolves-play\dump.request`, then
`python scripts\resolves.py <live>\resolves --against <live>\resolves-play --over 0.002`). Float
targets are compared as a display shows them: a fault in dark tones is a small number in linear
light. Blur: 64 of the frame's 67 resolves were equal, the exposure too, and the final image was
not; the pixels apart were the ones of a narrow band of one colour channel, a tenth of the
screen, which is what one wrong slice of a colour grading volume does
([NOTES.md](NOTES.md#resolved-images-that-outlive-their-memory)). More switches sort what is
left: `live.ps1 control "set rexnative_gpu_serialize true"` live (a fault that stays is not
timing), `control "set rexnative_texture_reload true"`, `live.ps1 audit` and `live.ps1 idle`.

`live.ps1 audit` checks the textures drawn with in the last second, in two lines when all is
well: first each one's guest memory against the hash taken when it was uploaded (a texture the
game rewrote without the cache seeing the write is listed), then each one read back from the GPU
against guest memory untiled now, subresource by subresource (a copy that went wrong, or
something else written over it, is listed with the levels that differ). A texture that holds
resolved data and differs from guest memory is listed apart: that is expected of a texture a
resolve wrote into, and it is where an image that outlived its memory shows (Blur's colour
grading volume: 4608 of 131072 bytes). Textures bound as a resolved image are counted only.

`live.ps1 idle` drops, in the running game, every resolved image that nothing was resolved into
for 60 frames (`idle 600` for another age) and names them in the log; the textures over their
memory are uploaded from guest memory again. A fault that goes away at that moment was a stale
image. Blur's patches went with it, 49 images dropped, one of them from the boot screens.

Two sessions working at once share the PC's one live game unless each sets
`$env:REXNATIVE_LIVE_STATE` to a folder of its own: `start`, `play` and `stop` act on the game
of that state. `play` takes the game from the trace's own path (`<game>\live\trace\<exe>-f<frame>.rxt`).

## Against a reference

`live.ps1 start -Oracle` runs the game with the Xenos plugin presenting and ReXNative drawing
beside it, both from the same guest frame. `live.ps1 oracle` dumps every resolve of the next
frame from both and prints only the ones whose mean difference is above 0.02 (`oracle 0.005` for
another threshold), each with a side by side PNG, then how many were compared and the first one
apart: that resolve's pass is where the frame went wrong (`scripts\resolves.py`).

`scripts\xenia.ps1` is the independent reference, Xenia Canary: `start <default.xex> [-RenderDoc]
[-Route ...]`, `keys`, `shot`, `capture`, `stop`, with keys posted to its window (X is Start,
Enter is A). Its captures have no ReXNative events, and it draws a frame with its own targets,
so its passes are matched by what they draw.

## A running game for experiments

Starting a game for every experiment costs minutes (logos, intro, menus). Instead,
`scripts\live.ps1 start -Dir <game dir> -Exe <exe> -Route "<keys>"` starts it once in a 1280x720
window and drives it to the problem; then each experiment takes seconds on the running game:

- `shot`: a capture of the window; `frame`: the same from the renderer itself, with no need for
  the window in front; `log`: the game's log; `stop`;
- `debug "<mask>"`: the renderer's switches (depth, stencil, cull, blend, alpha test off, skip a
  range of draws);
- `snap`: the render targets after given shaders or after a draw (`python scripts\snaps.py`
  turns them into images; a multisampled colour target is resolved first, a multisampled depth
  target is left out); `drawlog`: one frame's draws; `trace`: the guest push buffer of one frame;
- in `-Route`, `pad:A+START:200` presses the game's pad through the control file (no focus
  needed: in XInputGetState for a layer that has it, and with SDK patch 0045 on the SDK's merged pad,
  so a title screen that reads keystrokes takes it too, Diablo III's); `pad:none:600:ry=32767` holds a stick or a trigger
  meanwhile (`lx` `ly` `rx` `ry` from -32768 to 32767, `lt` `rt` from 0 to 255). A lone Start
  or Back needs about half a second: the settings HUD holds a short one back (its View + Menu).
- `live.ps1 control "peek 03FD1000 131072"`: how many bytes of guest physical memory there are
  not zero, and the first 32, in the log (whether the CPU wrote something or only the GPU did);
  `control "poke 0C93A000 3F800000"` writes dwords there (big-endian, as the guest's CPU), to
  see what the game makes of a value; `control "watch 0C93A000 read 8"` logs the guest
  functions that read or write a physical address through its three CPU views (hardware
  breakpoints; `watch off`); `scripts\rdoc.ps1 save <capture> -Event N -Texture T -X 4` saves
  a texture's mip 4.
- Without the Xenos copy (`--rexnative_capture_xenos=false`), `--rexnative_capture_burst=8`
  writes eight presented frames in a row, each from its own readback: one slot took every other
  frame, which hid a flicker that alternates frame by frame. A still scene shows a flicker best:
  any pixel that changes there is one (at a race start without throttle, only the crowd moves).
- `--rexnative_d3d_tap --rexnative_d3d_tap_check --rexnative_d3d_tap_check_range=4070-415F`: the
  push buffer decoded on its own and compared with the tracker at every draw, for those registers
  alone (vertex constants c28-c87 here), each draw that differs logged; the first one traces the
  next two frames (`rexnative-d3d-rangediff-f*.txt` in the trace folder, `# range_diff` lines).
  A mesh broken by one bone's vertices: its constants missed, this finds where.
- Sound: every `rexnative.d3d_stats_frames` frames the log has a `ReXNative audio:` line, the
  SDK's mix over those frames: streams open, frames queued, underruns (periods a stream had
  nothing queued: gaps and clicks), the latency from the game's Submit to the device and the
  output channels (a stereo device gets the 5.1 mix folded, LFE left out). The PC's Sega Rally race:
  0 underruns, 42 ms.
- Timing races with the render thread (a bug that `--rexnative_render_thread=false` or
  `--rexnative_gpu_serialize=true` hides): `--rexnative_render_thread_lockstep=true` makes each
  Swap wait until the render thread recorded the frame (the guest never writes ahead), and
  `live.ps1 control "set rexnative_texture_reload true"` uploads every cached texture again
  from guest memory at the next frame (a texture whose memory changed unnoticed). Blur's black
  patches kept both: not the guest writing ahead, not stale textures (they were a resolved
  image that outlived its memory, NOTES.md).
- `--rexnative_coherency_check`: each vertex and index range a draw reads is compared with guest
  memory, and a stale page is logged (slow). A mesh broken in whole 4 KB pages of its vertex
  buffer is a stale page; one broken by the vertices of one bone is a constant (NOTES.md,
  "Inline draws, found at run time").
- Frame generation: with it on, each capture (`touch <live>\cap\capture.request`) also writes,
  for eight frames in a row, the frame as presented, the frame generated before it and the
  HUD-less copy (`f<N>-fg-real.png`, `-fg-generated.png`, `-fg-hudless.png`), off the render
  thread. With frame generation on a capture does not hold the guest thread for the Xenos
  plugin's copy (`--rexnative_capture_xenos`): the half-second hold made FidelityFX see a scene
  change, and the next four generated frames, the ones the capture takes, were copies. A generated frame equal to the real one is a copy, not an interpolation;
  one between the real frames before and after it moves about a quarter of their two-frame
  motion (phase correlation of a strip). `rexnative.frame_generation_indicators` draws
  FidelityFX's marks on the generated frames (red band: reset, blue: scene change), and the
  log's frame statistics count the frames generated and the ones prepared in reset mode.
  The generated frames are captured for eight frames in a row, so each lies between two real
  ones it can be checked against: where it departs from their mean by more than they differ
  from each other, the display flickers (a moving high-contrast edge departs from that mean by
  itself, so compare runs with alike motion). `rexnative.frame_generation_debug` (live) puts
  FidelityFX's debug view in the generated frames: top row the game's motion vectors (grey: none),
  their depth priority and the optical flow; bottom row the disocclusion mask (yellow: seen in
  both frames, red: only in the previous one, green: only in this one, black: in neither), the
  frame interpolated from and the HUD-less frame. A flat grey optical flow while the view moves is
  the fault NOTES.md's "Frame generation's optical flow" tells of. `--rexnative_frame_generation_check`
  turns on FidelityFX's checks of its inputs, its messages in the log. The captures also write
  the scene's motion vectors, the frame generation's input (`f<N>-fg-motion.raw`: "RXMV", width
  and height as uint32, then rows of half-float pairs in UV, current to previous): warping the
  HUD-less frame before by them gives this one where they are right, and the error map shows
  where they are not (a band of the road whose draw read another mesh's vertices, NOTES.md).

## Snapshots from the player

Where something looks wrong, the player opens the settings menu (View + Menu on the Steam Deck,
Back + Start or F1 elsewhere) and presses Y (or the menu's Snapshot button). Eight frames later,
the menu gone, the renderer saves the frame as presented (`f<frame>-native.png`) and a frame trace
of the next three frames (`<game>-f<frame>.rxt`) in `<executable's folder>\snapshots\<date and
time>\`, with `snapshot.txt` (the frame and the renderer that drew it); a short note on the screen
says so. It needs no capture folder, does not hold the game, and works on the classic renderer
too; the newest five are kept. `live.ps1 control snapshot` takes one the same way.

The picture is what the player saw. The trace is what the game handed the renderer there, so a
snapshot taken on the Steam Deck plays on the PC with the same executable
(`live.ps1 play <trace> -Dir <game's run folder> -Exe <exe>`), without reaching the place: wrong on
the PC too, the fault is in the data or in how it is drawn; right on the PC while the Deck's
picture is wrong, it is in what differs on the Deck (its GPU and driver under Proton, its
settings). The ReXNative Manager sends the newest snapshots with a report from the Deck.

## The frame journal: the seconds before a snapshot

A glitch of a frame or two is gone before the player reaches the settings menu, and the
snapshot's picture and trace come after it. So the renderer keeps the last seconds in memory all
the time (`--rexnative_journal`, on by default; journal.h, frame_signature.h), and a snapshot
writes them beside its picture and trace:

- `journal.csv`: a row a frame for the last 1024 frames (34 s at 30 frames a second): its draws,
  clears and resolves; the draws skipped while their pipelines compile (`pending`), drawn on
  their unspecialized shaders (`generic`), failed, unsupported; the textures missing or stale;
  whether it was held back or shown with draws missing; its time and the GPU's; two hashes of its
  draw list; the pad; whether the settings menu was up.
- `events.csv`: each draw that was skipped or went wrong, with its index in the frame (the draw
  log's and RenderDoc's `d<index>`), its shaders' ucode hashes, its primitive and count, its render
  target and what happened.
- `tiles.bin`: each shown frame's signature, from one compute pass over the front buffer as the
  game wrote it: 32 x 18 tiles, each with its mean colour and its darkest and brightest pixel. A
  draw left out for a frame moves its tiles' mean, a few wrong pixels their extremes.
- `thumbs.bin`: thumbnails (256 x 144) of the last 150 frames shown, through the display ramp as
  the snapshot's picture.

While the settings menu is up nothing goes into the pictures' rings, so a snapshot taken from
the menu keeps the seconds before the player opened it; the files are written once the
snapshot's trace has its frames, which are in the journal too. The cost, always on: a few loads
and compares a draw, a row a frame, and a compute pass reading the front buffer once (25.6 MB of
GPU memory for the rings; ~21 MB more a snapshot). Measured on the Steam Deck (2026-11-28,
Geometry Wars 3's gameplay trace played as fast as it goes, headless, three runs each way): 0.14
ms of GPU a frame (3.04 against 2.89 ms: 0.4 % of a 30 fps frame); on the PC the CPU a draw is
the same with it and without (2.41 against 2.40 us). The Deck's runs without a frame cap also
showed 0.38 us more a draw: the GPU's extra work holding the CPU back, not the journal's own.

`python scripts\triage.py <snapshot>` reads them, without the game, in a second or two, and
writes `triage.md`: a report of a fixed form and size (under ~1500 tokens) for a person or a
model to read instead of logs and pictures, with `triage.json` (all of it) and
`triage-f<frame>.png` (the thumbnails before, at and after a glitch frame, the tiles marked, and
their difference):

- glitch frames: tiles that differ from the frames before and after while those two agree. Each
  tile has its own threshold, above its frame-to-frame noise (film grain) and above what it does
  by itself now and then (a game's flickering light, an edge moving unevenly), and the tile's own
  motion around the frame is taken off, so what is left is rare for that tile;
- what the renderer counted, in the whole journal and at each glitch frame, with the shader pairs
  of the draws behind it;
- a verdict from fixed rules (`pipelines`, `generic`, `textures`, `failed`, `draw_list`, `image`,
  `none`) and where to look next: settings to try and the functions in the code.

`--play` (with `--run <game run folder>` when the snapshot is not in it) plays the snapshot's
trace on the PC three times with the game's own executable, stock, with its journal
(`--rexnative_trace_play_journal`): whether the frames are the same every time, and how far they
are from the journal's frames of the same moment. `--variant NAME="FLAGS"` plays it again with
more flags and says whether the picture changes.

A snapshot from a build before the journal has its picture and trace only: `triage.py --play`
then plays the trace with the game's current build (its run folder from `--run`, or
`--work-roots` for a snapshot copied into `<...>\<slug>\snapshots\`), captures the third time
through and sets it against the picture, tile by tile. The Steam Deck's snapshots of 2026-11-21
to 27, played on the PC: Forza Horizon (two) and Red Faction Guerrilla looked like their pictures
(the fault, if any, is in the trace: it is the loop to fix it in); Blur's menu, a still scene,
did not (the picture has a car's image behind the menu that the replay has not: an image kept
from earlier frames, or the Deck).

`--rexnative_journal_test_skip=N` (live) leaves out one draw every N frames, another each time,
and notes it: a glitch made on purpose, to measure what the triage finds. Limbo on the PC
(2026-11-28), 40 s walking through the forest, a draw left out every 45 frames: 23 left out, 9
of them visible in the picture, 8 of those found (the ninth moved a few pixels by 45 levels), and
no glitch frame found elsewhere.

A real one from the Steam Deck (Geometry Wars 3, a first run without its pipeline cache, 2026-11-28):
a new object's first two frames, 5056 and 5057, were shown without one of its draws (`d21`, vs
`A437CE8D4D163471` ps `744FBDFA2F830A78`, pending: its pipeline still compiling), on the PC one
frame only. Since `--rexnative_pipeline_hold_min` (8, 2026-11-24) a frame waiting for fewer
pipelines is shown without their draws: on the Deck, where a pipeline takes 50 to 170 ms, an effect
seen for the first time is missing for two to five frames. In a game this busy (sparks, a strobing
grid at 60 frames a second) the picture alone does not tell those frames apart; the journal's
counters do, and the triage names the frames, the draw and its shaders.

`python scripts\triage_llm.py <snapshot>` hands `triage.md` and the code its verdict points to
(picked by the script) to a local model on an OpenAI-compatible server (llama.cpp's
llama-server, `--url`), once, and writes its answer as JSON (`triage-llm.json`: the cause, the
draws, the code, a fix, how to check it). The model and a game cannot share a 16 GB GPU: the
triage and its replay first, then the model.

Inkling 2 Mini (2026-11-28; llama.cpp with `--jinja`, half its experts on the CPU beside a running
game, ~21 tokens a second) on four real reports: the Deck's skipped draw above, Limbo's test skips,
Limbo with nothing found, Blur's old snapshot whose replay did not look like its picture. With the
sampling Thinking Machines evaluates it at (temperature 1, top-p 1, top-k 0, min-p 0; the script's
`--sampling`) and `reasoning_effort` `low` (the script's default), every answer was right and valid
JSON without a grammar, in 31 to 108 s: the frames, the draw and its shaders, `SelectPipeline` and
`Holds` with `pipeline_hold_min`; the test skips for what they are; nothing to fix where nothing was
found; the Blur picture as an image kept from earlier frames or the other machine, to be taken
again. `none` thought longer than `low` (it does not turn thinking off: 73 to 446 s), and `medium`
with a temperature of 0.3 thought past 21,000 tokens and 20 minutes without answering
(`--max-tokens` stops that). `--schema` makes the server hold the answer to the JSON form (a
grammar); it was not needed. What it does not do: a fix beyond the report's own lead (for the
skipped draw it set `pipeline_hold_min` back to 1, the stutter the default was made to avoid), a
patch that applies (no line numbers), or code it was not shown; where nothing was found it may
point at the weak candidates (Limbo: the boy's head, where his eyes are missing on the native
renderer).

Ternary Bonsai 2.5 27B (PrismML, from Qwen3.8-27B; its Q2_0 file, 7.7 GB, on llama.cpp b12676:
131072 tokens of context fit the 16 GB GPU with a q8_0 KV cache) on the same four, `--model
bonsai25` (the script's `bonsai` profile: reasoning_effort medium, temperature 1, top-p 0.95,
top-k 20, min-p 0): all right, 40 to 144 s, 31 to 42 tokens a second; Limbo's test skips read
more plainly than Inkling's (which, on the full GPU, called the verdict an overstatement). With
`--wide` (the whole draw path and the pipeline store, ~20,000 tokens of code) it answered in 176 s
and added the lead the narrow excerpt could not give: the pipeline cache's prewarm, so that the
pipeline is ready before its first draw. Inkling with `--wide` patched `Holds()` to hold every such
frame. Both: no line-exact patches.

PrismML's own way on an NVIDIA GPU is faster: its PTQ1_0 file with the MTP head (6.2 GB) on
PrismML's llama.cpp build (prism-b12220, CUDA 13.3) with multi-token prediction (`--spec-type
draft-mtp --spec-draft-n-min 0 --spec-draft-n-max 3 --spec-draft-p-min 0.1`; 65 % of the drafts
taken): 78 to 101 tokens a second, the same four right in 15 to 39 s, 64 s with `--wide`
(15.6 GB of the GPU with 131072 tokens of context and a q8_0 KV cache). That is the setup to use;
the answers still sometimes leave out a field (`--schema` holds them to the form). A busy report
thinks longer: Forza Motorsport 4 on its track (2026-11-30: 134 glitch frames, 3,442 faults counted,
four pictures) used all of the 16,384 tokens the profile then gave and no answer came. The profile
now gives 32,768 (with the ~8,500 of the prompt, still within a 49k context), and when the thinking
runs out anyway, the thinking goes back to the server as the start of the model's answer, closed,
and the model writes the answer it leads to (`retry` in triage-llm.json); the thinking is not
skipped, since an answer without it is a worse one. `--prompt-out <file>` writes the question (its text, the pictures, the
answer's form) as JSON instead of asking a server, for another model to answer: the ReXNative
Manager gives it to Claude's small model, its first pass since 1.59.0 (the local model stays an
option there).

Qwen4 35B-A3B (2026-12-07; Unsloth's UD-IQ4_XS with its mmproj, the pictures read on the CPU,
llama.cpp b12977 with 25 layers of experts on the CPU of a 16 GB GPU; the script's `qwen4` profile:
`reasoning_effort` low, temperature 1, top-p 0.95, top-k 20; `--images --schema` and the player's
words, as the Manager asks) on eleven questions, each also put to Claude Haiku: the eight cases
above (Geometry Wars 3, Limbo twice, Blur, Castle Crashers four times) and three Forza Motorsport 4
reports with a known outcome. All right but one half, at 30 to 37 tokens a second: the eight in 48
to 191 s (Geometry Wars 3's skipped draw with its frames, shaders and `pipeline_hold_min`, as a
setting to try, where Haiku said nothing to fix); Forza's career menu in 154 s, the snapshot's
steady magenta and green car as the fault and code to change (Bonsai had read a pipeline flicker
there and its setting closed the report); Forza's track (134 glitch frames, where Bonsai thought
16,384 tokens and gave no answer) in 646 s and 20,856 tokens, the flicker as pipelines compiling
and the picture's hard dark wedge beside the car as a separate steady fault, which it was (a shadow
map's clear, af0267b); a second track snapshot, where that wedge is faint, the flicker only. Haiku
gave the same answers in 12 to 70 s, for $0.004 to $0.017 each. At `reasoning_effort` high the
career menu took 1,119 s (23,650 tokens) for the same answer. Its template takes the efforts
xhigh, high, low and off and refuses the others (none, medium) with an error; no thinking is
`enable_thinking` false (draft_release_notes.py falls back to it).

`--images` hands the model the triage's pictures of its glitch frames (Bonsai 2.5 sees them through
its mmproj, kept on the CPU with `--no-mmproj-offload`). A game the tools had not seen, Castle
Crashers (2026-11-28, a first run without its pipeline cache, a snapshot in the menus and one in
the first level), all with Bonsai: in the level the tiles found 59 glitch frames with no fault
counted, two-frame flashes where the hero is; Bonsai looked at the three pictures, called each the
game's own animation (a sword swing's arc, a pose) and advised no change, which they were (113 s).
In the menus it read 14 shown frames with no draw between frames with draws, and a draw list unlike
its neighbours', as the game's own or draws the hooks did not see, to be told apart with a draw
log of a replay there (23 s). No draw was skipped or failed in either. Pictures are made for the
first three glitch frames that the thumbnails (the last 150 frames) still hold.

The same on the Steam Deck (its own settings, headless through `live.sh`, a first run): two
snapshots in the first level brought to the PC, the triage, then Bonsai with the pictures in 55 s
each (the 131k context through `iniciar-bonsai.bat`): the 44 and 55 glitch frames called the
game's sword swings and hit sparks, which they were, and no change asked of the renderer. The
trace of one, played on the PC (`--play`), drew the Deck's frames to within 0.01 of their tiles.
No draw was skipped in those 17.6 s: the level's pipelines had compiled before them.

A local model's answer has two fields for whoever acts on it next: `action` (`none`: nothing in
the renderer to fix, the game's own effect or a test; `setting`: a setting the report names is the
thing to try, in `setting`; `code`) and `brief` (where to start, for the engineer or the stronger
model that fixes it). The ReXNative Manager reads them before it calls Claude on a report.

### A crash from its log

`python scripts\crash_card.py <log> [--out <folder>]` writes `crash.md` (under ~1500 tokens) and
`crash.json` from a game log, without the game: the crash report's exception, its guest address
and thread, the backtrace past the exception handler; the critical, error and warning lines of the
10 s before it, each told once with how many times it came; the last info lines (what the game was
doing); and a class from fixed rules: `missing_function` (with the addresses), `gpu` (the device
removed or hung), `mount` (a drive the title opens that is not there), `null_read`, `fault`,
`assert`, or `no_report` (the log ends without one: a freeze, a quit). `triage_llm.py <folder>
--crash` hands the card to the local model, which answers with the cause, the lines that show it,
where the fix goes, an `action` (`functions`, `none`, `code`) and a `brief`. Three Deck crashes of
2026-11 read this way: Forza Horizon's (a `cache:` drive the runtime did not mount, the card's
class `mount`; fixed by mounting one), Forza Motorsport 4's (`gpu`: the device removed at the
first race), Renegade Ops' (`null_read`: the guest read address 0 just after the game failed
to open its menus' and levels' files under `dropzone\`). Bonsai 2.5 read each card in 15 to 35 s:
the `cache:` drive, the missing function, the GPU hang (its lead there, an index buffer, was not
the fault). The card and the model's reading in front of Claude, on Forza Horizon's crash from the
commit before its fix (Claude Opus, high effort, a history without the later fix, stopping at the
edit): 20 turns, 169 s and $0.73 of usage, against 44 turns, 332 s and $1.41 with the log alone.

A missing function is the one a log fixes by itself: `python -m rexnative project <work>
--functions-from <log>` adds each address the log reports to hints.txt, runs codegen and builds
again (discover's round, without running the game); an address that was already a hint (codegen
did not keep it as a start) is said and not tried again, and the exit code is 3 when nothing was
added.

## On the Steam Deck

`python scripts\deck_drive.py <work>\<game> <label> "<at>:<item>,..." <end> [flags]` starts an
installed game from Steam with extra flags and, at the given seconds, sends keys, takes the
renderer's captures (`cap`), sets draw-debug switches (`dbg<mask>`) and reads the APU's power
(`pwr`); the captures and the log come back to `<work>\<game>\deck`.

`bash scripts/deck/measure.sh <work>/<game> <exe> "<keys>" <wait s> "label:flags"...` measures a
game once per variant of its flags: deck_drive starts and drives it, and `<wait>` seconds in, 25 s
of its CPU per thread, the APU's power, the GPU's busy share and clocks (`sample.py`) and every
wineserver's CPU (`ws.sh`); then its log's frames over 50 ms, mean frame time and step gate lines
(`summary.sh`). Two runs of each variant, interleaved, before believing a difference: a scene a few
seconds apart moves the APU by watts. On the Deck, `states.py <exe> <s>` gives each busy thread's
context switches a second and where it waits (thousands of voluntary switches at moderate CPU is a
polling loop; `--runtime.wait_stats=true` then names what it waits on, and for yields where they
come from), and `survey.py ~/Games/ReXNative` every game log's share of windows below its frame rate.
`--clean` removes the tools from the Deck. Routes that reach gameplay (deck_drive keys go to the
game's own display): Forza Horizon `42:Return,50:space,58:space`, Iron Brigade
`25:Return,35:Return,45:space,55:space,65:space`, Overlord II `45:Return,60:space,70:space`.
In a route `+e` holds E down until `-e` (the right trigger with `--hid.mnk_mode`: a racing game's
accelerator; steering blind ends against a tree).

A frame that takes 45-70 ms now and then while the game stands still: its line in the per-frame
CSV (`--rexnative.csv`) tells where. With `swap_fence_us` (the swap waited on the GPU) and a
`gpu_busy_ms` three or four times the median for the same draws, the GPU went slow. On the Deck,
`gpuclock.py <s> <out.csv>` writes the GPU's clock and busy share and the APU's power every few
ms, and `threadtrace.py <exe> <s> <out.csv>` every thread's run time every 20 ms beside them, all
on CLOCK_MONOTONIC_RAW, the CSV's `t_ms`. Forza Horizon (2026-11-25): in those frames the GPU ran
at 200-450 MHz at 100 % busy (1040 MHz otherwise) with the APU at its 15 W limit, while two of
the game's job threads burst to a core each at 3.5 GHz for 100-160 ms: the CPU took the power the
GPU needed. The game's own work, not ReXNative's or a poll; Steam's performance settings (a
manual GPU clock, a CPU clock limit) are the player's to try.
