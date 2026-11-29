# The ReXGlue SDK for ReXNative

ReXNative's renderer builds against the ReXGlue SDK with a fixed set of patches: the ReXGlue
**v0.11.0** release (the commit in `rexglue.lock`), then `patches/v0.11/` in file name order.
`scripts/build-sdk.ps1` fetches, patches, builds (LLVM 20, the SDK's `win-amd64` preset) and
installs it, and checks out the AMD FidelityFX SDK at `fidelityfx.lock`; it prints the paths to
give `rexnative_add()`.

ReXGlue v0.11 reorganised the SDK: modules and GPU drivers are DLLs loaded at run time, the Xenos
GPU code is private (`src/gpu/xenos`), cvars became settings (`--scope.name`), and builds need
clang 20 or later. ReXNative's renderer stays in the game's executable: it compiles the SDK's
shader translator from the source tree (`renderer/src/native/shader_xlate.cmake`), reaches the app
through `renderer/src/host.h` (the window, input, guest memory, the XAM dialogs) and keeps its old
option names as aliases of its `rexnative.*` settings (`renderer/src/compat/rex/cvar.h`).

## The patches

Ported to v0.11 from the v0.10 series (pgr4-native's generic patches, From Dust's SDK changes,
ReXNative's own), plus what v0.11 needed for a host renderer. Each patch's subject says what it
does; in short:

| Patches | What |
|---|---|
| 0001-0004 | Codegen: the manifest left alone when its `sdk_version` is older; a spin-wait hint for `db16cyc`. Kernel: `ObCreateSymbolicLink`'s prefix compared as a plain string. Threading: `Win32Thread` priority from the cached value (pgr4-native) |
| 0005, 0006, 0009 | The host renderer's side of the Xenos driver: the gamma ramp accessors, `gpu.xenos.skip_draws` (the driver keeps fences, write-backs and interrupts but does no draws, resolves or swaps), `gpu.xenos.occlusion_query_external` (pgr4-native) |
| 0007, 0008 | Audio: the XMA loop subframe end, and a frame whose header straddles a packet (pgr4-native) |
| 0010 | Motion vectors for temporal upscalers: vertex and pixel shader modifications that run the vertex shader again with the previous frame's constants (pgr4-native) |
| 0011, 0012 | 8x host render targets get the alpha to coverage of 4x; RTV path colors clamped to the render target format's range (pgr4-native) |
| 0013 | From Dust's SDK changes: the per-draw pixel constant hook (`rex/xenos/draw_hook.h`), integer texture fetches folded into `exp_adjust` (`rex/xenos/integer_fetch.h`), `function_table_base`, `vmaxuw`, the device path module lookup, the `RtlRaiseException` log, the Vulkan stencil bit transfer fix |
| 0014 | Codegen: `setjmp_address` / `longjmp_address` may be arrays (every address a game calls them at) |
| 0015 | `gpu.xenos.present_external`: while set, the Xenos driver takes its presenter off the window (releasing its swap chain) so the native renderer presents into it, and gives it back for the stock renderer (F9) and the XAM dialogs |
| 0016 | The integer fetch without its environment toggle (the SDK builds with `-Werror`) |
| 0017 | `rex/xam/ui.h`: `XAMIsUIActive` exported, so the renderer gives the window back while an XAM dialog is up |
| 0018, 0020 | Codegen: every copy of the millicode helpers found and named apart (Jet Set Radio links them twice; v0.11.0 stopped at its pdata) |
| 0019 | The guest's gamma ramps published by the command processor (`rex::xenos::GetGammaRampView`) |
| 0021, 0023, 0024, 0026 | Steam Deck performance (pgr4-native): shader constant writes off the special register path, and an unchanged constant or range changes no binding; no XMA worker wake after an inline kick decode; a single-range shared memory request without the vector, sort and merge; the xmaframes decoder flushed instead of reopened (`thirdparty/ffmpeg-overlay/wmaprodec_xmaframes.c`) |
| 0022 | Guest physical memory in a section of its own, committed when it is created: under Wine a protection change on a view of a section that commits on demand goes through wineserver (pgr4-native) |
| 0025 | The entry XEX's image size checked against the one codegen recorded: a missing or different title update stops with an error instead of running code over another image (pgr4-native) |
| 0027 | A receive on a datagram socket that was never bound fails with `WSAEINVAL`, as on Windows and the console: under Proton it waited forever (Castlevania: Symphony of the Night and 3D Ultra Minigolf stopped at their first frames on the Steam Deck) |
| 0028, 0029 | Pixel shaders (pgr4-native): computed-LOD fetches sampled with `sample_b` instead of derivatives and `sample_d`; `Modification::pixel.textures_unsigned`, set by the renderer when every texture the shader reads is unsigned (`SpecializePixelTextures`): the signed sampling and the sign, gamma and exponent conversions go |
| 0030 | XAM gets a title workspace that follows the current heap: the one it kept a reference to was replaced when the executable asks for another workspace size, and Brothers - A Tale of Two Sons crashed in `XamAlloc` |
| 0031 | A fetch constant written again with its own value still drops its vertex buffer's residency (0021's early return had kept it: a buffer the title refilled in place was drawn with the previous draw's vertices on ReXGlue's renderer) |
| 0032 | An overlapped receive (`WSARecvFrom` with an `OVERLAPPED`) on a datagram socket never bound fails too, as 0027's blocking ones do |
| 0033 | The D3D12 presenter's guest output for a host renderer that presents the title itself (`rex/xenos/draw_hook.h`, `CopyGuestOutput`): copied into the host renderer's texture on the driver's queue, which signals the host renderer's fence. ReXNative shows ReXGlue's frames through its own swap chain while ReXGlue's renderer draws, so the window never changes hands (under vkd3d-proton it could not) |
| 0034 | Codegen: a function with its nonvolatiles in locals that calls a register-sharing function puts ctx's own values back after the call (a shared caller further up keeps its registers there; Minecraft's new worlds crashed) |
| 0035 | 0033's copies keep the guest output they read until they are done: a front buffer of another size released the image a copy still read |
| 0036 | Asynchronous reads and writes return STATUS_PENDING as the console does (Xenia canary's rule: always in a content package, otherwise only unbuffered ones that succeeded); the request is still done at once. Minecraft's Load tab waited forever for a pending read of its save list |
| 0037 | A XEX header patch runs its whole delta list (the descriptor's size, as Xenia), not only the first entry: a DLL module's title update patch starts with copies, and Forza Horizon's two modules failed the key check ("image key does not match", status 9) |
| 0038 | A fake occlusion result (`query_occlusion_fake_sample_count`) is a running sample counter written to every EVENT_WRITE_ZPD report, BEGIN or END, as Xenia canary's fake mode: writing 0 where D3D left no 0xFFFFFEED read every query of a QueryBatch but the last as 0 samples, and Halo: Combat Evolved Anniversary culled its menu's ship and ring |
| 0039 | `XamSwapDisc` sets its completion event when the title asks for the disc that is running (the execution info's `disc_number`), as Xenia canary does: the stub never set it, and Deus Ex: Human Revolution Director's Cut waited on its "insert disc 1" screen as a new game started. Another disc is logged and left to the title's prompt |
| 0040 | `kernel.user_name` names the signed-in profile (its gamertag, up to 15 characters); it was always "User", which Diablo III shows under P1 |
| 0041 | The system dialogs (keyboard, message boxes) scale with the window, `ui.dialog_scale` (0: once per 360 lines, 2x on the Steam Deck's 800), and a prompt stays centred: Diablo III's hero name prompt was a small box on the Deck |
| 0042 | The system dialogs answer to the pad and the keyboard (D-pad or left stick to move, A or Enter to press, B or Escape for the last button), read past the title's input block (`IInputSystem::GetStateForUI`, last in the interface); a message box's text wraps at about 45 characters, and its answer is logged. Asura's Wrath's "saved data does not exist" box could only be touched on the Steam Deck |
| 0043 | Pixel shaders: `kSysFlagColor#GammaSrgbView`, the PWL gamma color decoded with the sRGB curve, for a k_8_8_8_8_GAMMA target the host writes through an sRGB view so it blends in linear color: the view's encode then stores the PWL value the console's EDRAM holds. Linear color written as it was came out as the sRGB curve's value, about three times the PWL one near black (Iron Brigade's title screen had grey blacks) |
| 0044 | D3D12: a two-sided draw's back faces take `RB_STENCILREFMASK_BF`'s stencil reference (`OMSetFrontAndBackStencilRef`, where the device has D3D12 options 14), as the Vulkan backend already does; one reference for both faces otherwise. Xenos keeps one for each face; with one for both, a two-sided draw without culling wrote the front's with its back faces (Forza Horizon's foliage, though its picture does not change: docs/NOTES.md) |
| 0045 | Input: `rex_hid_set_pad_overlay` (C linkage, found with `GetProcAddress`) sets a function called on each read of a user's merged pad state, after the deadzones, so `GetState`, the keystrokes made from it and `GetStateForUI` all see what it adds. ReXNative's control file `pad` presses through it: a title screen waiting for its START with `XInputGetKeystroke` (Diablo III's) takes it; the renderer's `XInputGetState` hook alone did not reach the keystrokes |
| 0046 | Pixel shaders: `Modification::pixel.textures_unorm8`, point-sampled 8-bit texels as `(x + (x >> 7)) / 256` for Forza Horizon's motion blur. Replaced by 0049, which takes it out again |
| 0047 | Xenia canary's game patches: a file beside a module in its format (`game:\default.xex.patch.toml`, from its game-patches repository) is applied once the module is loaded, its enabled patches only, when its title id and one of its hashes are the module's (Xenia canary's module hash: XXH3-64 over the code pages, the import thunks rewritten `sc 2; blr; nop; nop`). Codegen and the title load the module the same way, so a code patch is in the recompiled code and a data patch in the title's memory. Every load logs the module hash. ReXNative's FPS Boost (`rexnative/fps_boost.py`) |
| 0048 | `XamGetLanguage` returns the console's language (`kernel.user_language`), as `XGetLanguage` does: the stub returned 0, so a title that asks XAM directly (Diablo III, Geometry Wars 3) stayed in English whatever language was set. The ReXNative Manager's per-game Language sets `kernel.user_language` |
| 0049 | Xenia canary's DXBC translator fixes (2026-11-24, docs/NOTES.md): texture fetches return what Xenos returns, from a per fetch constant `texture_integer_scale_bits` (`rex/xenos/texture_integer_scale.h`): fraction fetches of fixed-point formats rounded to 16 fractional bits (Forza Horizon's motion blur compares 0x80 with 32897 / 65536), integer fetches scaled per component and rounded, unsigned-biased components as signed offset binary; the D3D12 backend no longer folds integer scales into exp_adjust. The Xenos plugin's Vulkan backend is unchanged (its SPIR-V translator has none of this and keeps `integer_fetch.h`), so its texel values differ from D3D12's. Also: a two-component scalar op's second operand is Z beside a three-source vector op; signed memexport's rounding bias no longer overwrites the value; vertex words past the fetch constant's size read 0; a stacked texture's layer is clamped; an unnormalized fetch locked to one mip uses that mip's size |
| 0050 | `PM4_WAIT_IB_PFD_COMPLETE` and `PM4_EVENT_WRITE_CFL` (the latter a fence like `EVENT_WRITE_SHD`): unhandled, they dropped the rest of their buffer with its fences (canary 3e9d62f, 28c265e) |
| 0051 | Texture layout and samplers as in Xenia canary: a packed level 0's whole tail at base_address, 2x1 packed along X, 2D array mips aligned to four slices, a volume's depth per level, exact tiled 3D bounds (a unit test checks them against every block), a base page kept beside a separate mip page with the base map sampling level 0, and `force_bc_w_to_max` |
| 0052 | MIN and MAX blending of RT0 with SRC_ALPHA and ONE: the pixel shader premultiplies by alpha, the source factor D3D12's blender ignores for MIN and MAX and Xenos applies (canary 0676416); the D3D12 pipeline cache and ReXNative set `Modification::pixel.rt0_premult_*` |
| 0053 | The Xenos plugin's texture cache: a texture's destructor reads its watch handles under the watch lock (a watch fired in between was unlinked twice: Edge aa94c6a2), and a texture whose range the CPU invalidated while it loaded stays outdated (`SharedMemory::IsRangeValid`, canary 9781a75) |
| 0054 | Transcendental shader results (EXP, LOG, RCP, RSQ, SQRT and their variants) rounded to 21 mantissa bits, RCP and RSQ through DIV and SQRT (canary 3a44f20: Ace Combat 6's ground) |
| 0055 | A 64bpp clear value's low 32 bits are `RB_COLOR_CLEAR_LO`, its high 32 `RB_COLOR_CLEAR` (canary 16e1eb8: the resolve clear swapped them) |
| 0056 | A unit test of 0049's per fetch constant conversion bits (`tests/unit/gpu/texture_integer_scale_test.cpp`) |
| 0057 | Guest events, semaphores and critical sections wait in user space (`runtime.fast_waits`, on; `false` keeps every old path). Under Proton each operation on a host event or semaphore was an ntsync system call, a wait on an object not yet signaled slept at once, and every wait also wrote the thread's CPU time with `GetThreadTimes`, a wineserver round trip that blocks: Iron Brigade's main thread made 24,000 voluntary context switches a second, its three job workers 7,300 each. Now an event's or semaphore's state is an atomic word (`kernel/object/fast_sync.h`): a set or release with no thread queued only changes it; with threads queued the signal goes to them first, oldest first, as on the console (a set followed by a reset still releases them, a later wait cannot take their count); a wait takes the word, spins `runtime.wait_spin_us` (6 us, TSC and pause), then sleeps on its own thread's word (WaitOnAddress, a futex under Wine), woken by stop, suspend and APC requests too. Waits only the host can do (several objects, alertable, signal-and-wait) move the object to its host primitive for good (logged). `RtlEnterCriticalSection` spins the same 6 us by the clock whatever the title's spin count; `ResolveObject` finds a known object without the identity lock; `kernel_time` is refreshed at most every 4 ms. `runtime.wait_stats` logs each thread's waits by kind every 5 s. Unit tests: `tests/unit/kernel/fast_wait_test.cpp`. Steam Deck, same scenes, `fast_waits` false -> true (game CPU in % of one core): Iron Brigade 60 fps (FPS Boost, MSAA) main thread 24,000 -> 1,900 switches a second, workers 7,300 -> 300, game 266 -> 210 %, wineserver 27 -> 8 %, APU 14.9 -> 8.2 W, CPU 3,350 -> 2,400 MHz, 59.4 -> 60.0 fps; at 30 fps with the Deck's defaults, Iron Brigade (no FPS Boost) 208 -> 168 %, 6.06 -> 5.71 W; Forza Horizon driving 236 -> 206 %, 6.54 -> 6.06 W; Overlord II 115 -> 94 %, 6.13 -> 5.73 W, the frame pacer staying at latency 1 where it went to 2 for a while before |
| 0058 | Guest delays and yields stay in the process under Wine (`runtime.fast_sleeps`, on). A delay (`KeDelayExecutionThread`, a game's `Sleep`) armed a high resolution waitable timer and waited on it alertably, two wineserver round trips under Wine, and spun its last 250 us; an alertable yield (`Sleep(0)`) was `SleepEx(0, TRUE)`, a wineserver round trip too. Now a delay sleeps on the thread's park word (0057's) with `rex::platform::SleepOnWord`: `RtlWaitOnAddress` with a 100 ns timeout, a futex in the process under Wine; on Windows it declines (that sleep rounds up to the timer period) and the timer stays. Stop, suspend and APC requests end it as they end a fast wait, their host callback then runs, and an alertable delay returns `STATUS_USER_APC`; an alertable yield looks at the park word and calls `SwitchToThread`. `REX_PLATFORM_HAS_SLEEP_ON_WORD` tells code built against several SDKs. Steam Deck, two runs each: Iron Brigade at 60 fps, its `Sleep(1)` thread 24 -> 8.5 % of a core, main thread 52 -> 44 %; Forza Horizon at 30 fps, wineserver 12 -> 6.5 %, its `Sleep(1)` thread 37 -> 21 % |
| 0059 | `NtQueryInformationFile`'s `XFileSectorInformation` (a sector made from the path's hash) logs its stub once a run: Forza Horizon asks it about twice a second, 1291 log lines in ten minutes |
| 0060 | With `runtime.wait_stats`, a thread yielding 1,000 times a second or more shows where its yields come from (the two return addresses above the call, from the guest stack's back chain): "yields from 82B2A85C < 82616CD4" found Forza Horizon's render thread polling for a new simulation step |
| 0061 | A plain `dcbz` clears the whole 128-byte line, as `dcbzl` does: Xenon has no 32-byte cache block, and Lazy Raiders zero-fills its hash buckets with one `dcbz` per 128 bytes, so the 32-byte clear left stale pointers and its main thread looped forever at the title screen (upstream rexglue-sdk PR #628, issue #627; Xenia canary 72ce130971). In the shared SDK since before 0057, added here 2026-11-25 so a build from these patches has it |
| 0062 | Faster codegen on big games, the same output: each function written on its own thread (`REXGLUE_CODEGEN_THREADS`, 1 = as before), a function outside every code region remembered instead of retried (Iron Brigade logged the same warning 284,670 times), GapFill's cleanup by base. Linux, 12 threads: Limbo 10.6 -> 6.2 s, Iron Brigade 37.8 -> 21.9 s, Burnout Crash 98.7 -> 43.1 s (upstream PR #622). In the shared SDK since before 0057 |
| 0063 | 0062's `REXGLUE_CODEGEN_THREADS` read with the platform helper (`getenv` is deprecated on Windows, an error with `-Werror`) |
| 0064 | Codegen indexes the unresolved jumps by target and the functions still to discover, so adding a function no longer walks every function twice (GapFill); the discovery order is unchanged. In the shared SDK since before 0057 |
| 0065 | The utility drive: `cache:`, `cache0:` and `cache1:` as writable host folders in `<app.user_root>\utility`, mounted before the hard disk's null mount (as Xenia mounts them). A title's `XMountUtilityDrive` fails here (it checks the partition's device type), and Forza Horizon found no `cache:` for its replay and ghost streams. Unit test in `tests/unit/filesystem/file_system_test.cpp` |
| 0066 | A guest thread polling with yields sleeps a little between them (`runtime.yield_backoff_us`, 200, with 0058's `fast_sleeps`): 16 yields in a row, each less than 2 ms after the last, and each further yield sleeps that long on the park word; a low priority thread's yield sleeps 100 us instead of spinning. Steam Deck: Forza Horizon's render thread (12,000 polls a second for its next simulation step) 97 -> 62 % of a core, the APU 12 -> 8.3 W, frames over 50 ms about halved; Iron Brigade at 60 fps and Overlord II unchanged (they do not poll) |
| 0067 | `hid.sdl.update_on_read` (off): SDL pads updated when the title reads them (`SDL_UpdateJoysticks` in the SDL driver's `DrainAndLock`, SDL's automatic update off), not every millisecond in the UI thread's event wait, which under Wine woke the Steam Deck games' main thread about 3,030 times a second (3.7-3.9 % of a core, and wineserver round trips). Overlord II on the Deck: the main thread no longer busy, the wineserver 4-5 -> 3-4 %; the keyboard pad drove it into its level. Off until a pad is tried with it |
| 0068 | `NtYieldExecution` (a title's `SwitchToThread`) through 0066's yield backoff too (`KernelThread::ParkYield`): it yielded the host processor each time. Steam Deck, Forza Horizon: the thread waiting on its job thread's work yielded about 26,800 times a second in each burst, then 570; the game's CPU 233-239 -> 220-228 % of a core over three runs against two, frame times unchanged (the GPU throttles in those bursts, the APU at its 15 W limit with the GPU at 200-450 MHz, come from the job threads' own work). Windows unchanged |

Left out, as the v0.11 port notes record: pgr4-native's statistics patches (0018, 0032), and the
prebuilt resolve shaders of the v0.10 series' `0002` (v0.11 has no sources to rebuild them from).
Not needed on v0.11, which has equivalents of its own: pgr4-native's other Deck pacing and lock
patches (0009, 0011-0013, 0015-0017, 0020) and the key bind repeat (0019). Fixed upstream
since: the `XThread::Resume` and timer queue patches, the physical write fault race, the
achievement toast's repaint, the shared memory cleanup on Linux.

## Licenses

ReXGlue is BSD-3-Clause, with code from Xenia (BSD-3-Clause). Several pgr4-native patches port
code from Xenia Canary (BSD-3-Clause; each names the Canary commit and files); pgr4-native's
patches are MIT ([THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md)). The renderer's FSR 1
shaders (`renderer/src/native/shaders`) are the prebuilt bytecode of the ReXGlue v0.10 SDK's
presenter (BSD-3-Clause), built from AMD's FidelityFX FSR 1 (MIT). No game data is in any of them.

A kit packed before 0049 (the Steam Deck's, `make-rexglue-kit.sh` on the PC) still builds: the
renderer sees no `rex/xenos/texture_integer_scale.h` (`REXNATIVE_SDK_0049` in
`renderer/src/native/sdk.h`), folds integer fetches into exp_adjust as before 0049, leaves 0052's
MIN/MAX premultiply out and keeps pipeline key version 4. Pack the kit again to get 0049 onward.

## Updating

`scripts\update-sdk.ps1` moves the SDK to a newer ReXGlue commit, by default the newest nightly
prerelease: ReXGlue tags `nightly-YYYYMMDD-<commit>` on each day its `development` branch moves,
and its releases come from that branch. The script checks that commit out in a clone of its own,
applies the patches there as commits (`git am --3way`) and drops the ones the commit already has
(taken upstream). It then builds and installs the SDK with ReXGlue's unit tests (`build-sdk.ps1
-Tests`), with `-Games` builds and starts games against it, and with `-Promote` writes
`rexglue.lock` and the patches again for a commit here. `-Check` only says whether a newer
nightly exists and whether the patches apply. A patch that conflicts stops the script in the
middle of `git am`: fix the files in the clone, `git am --continue`, and run it again. The
script's header has the details; `<Dest>\update-status.txt` says what a run did.

To move by hand instead: change `rexglue.lock`, check that commit out in a clone of your own and
apply the patches there as commits (`git am --3way sdk/patches/v0.11/*.patch`), fixing each one
that no longer applies (`git am --continue`); then write them again from that tree (`git
format-patch <lock>..HEAD`) and build it with `scripts\build-sdk.ps1 -SdkSrc <clone>`.
`build-sdk.ps1` itself applies them with `git apply` (no commits) and stops at the first that
fails: a stopped run's tree is half patched, so delete it before running again.
