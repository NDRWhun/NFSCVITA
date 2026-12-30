# Development settings

Settings for development builds: A/B comparisons, native-versus-translated checks, experiments and diagnostics.
They go in `ux0:data/NFSCVITA/nfscvita.cfg`, one `key=value` per line; the first value of a key wins, and keys after the 128th are ignored (with an error line). The log is
`ux0:data/NFSCVITA/nfscvita.log`. Settings verified on the device are fixed in code and have no key.

The playtest build (`tools/build.ps1 -Playtest`) reads only `rear_touch` and `front_touch`;
every other key gets one `[error] nfscvita.cfg: <key> is not used by this build` line and is ignored.
It has no benchmarks, timing log, census, shadow comparisons, watchdog detail or crumbs, `fault_test`, `tty_log`
or host heap diagnostics, and its log holds only the `[note]`, `[error]` and `[fatal]` lines.

## Input

| Key | Default | Effect |
|-----|---------|--------|
| `rear_touch` | `1` | `0` turns the rear touch inputs off |
| `front_touch` | `1` | `0` turns the front touch input off |

## Fixed behaviour

- Core 3 is used when CapUnlocker gives it: sound output, timer service, guest helper and file threads, the world texture
  builder, the mixer's block service worker, a command list helper and movie decoding run there, else on cores 0-2.
- A track section activation begun in the serial part's deferred file callbacks runs in steps (one chunk load each),
  at most 6 ms of them a frame; game code that needs the section finished runs the rest at once. With `perf_log` the
  serial line's `loading:` part counts them as `steps` and `forced`.
- The game's back buffer is 848x480, the display's 16:9 shape, whatever its resolution setting says (0x712ac0); the
  camera's aspect, the render targets and the world markers follow it. The 3D scene is drawn at that size, the last
  pass (visual treatment and HUD) at the display's 960x544.
- A gamma ramp within 2 of 255 steps of the identity (the game's brightness 48 to 52, its default) is not applied: the
  last pass then draws to the display without another full-screen pass.
- Each race frame's display call (Main_DisplayFrame, on its own thread on core 2) starts after the frame's front end
  update, beside the second event flush, sound, loading service and frame end; the display thread's front end layer
  (0x730cb0) and FEngine::Render wait until MainLoop's FEManager::Update has run (or render the front end as it is
  when the game thread waits for the display call or the Direct3D layer, or after 100 ms). The sim's world, render and
  camera updates run once at the end of the frame. With `perf_log` the second timing line gains an `overlap` part
  (window, barrier, display call, lock and Direct3D waits, and the critical section waited for most with its owner),
  and a `display blocked` line follows (the display call's time split into CPU and waits, the display thread's waits
  for the game state lock and the holds by other threads during them). The serial line gives the display thread's
  waits for FEManager::Update and a `handoff` part on the frame's first wait for the display call: the display
  thread's start latency (`go`), the wake-up after its end (`wake`), the execution lock retaken after it (`relock`;
  `lock taken`), the waits begun after the call had ended (`late`) and the display thread's waits for the section list
  copy (`copy waits`); then per frame `period = call + go + wake + relock + late + serial + rest`.
- The GPU command lists are recorded by the render thread and helpers on core 3 (with CapUnlocker) and core 2. The
  core-2 helper (priority 80) claims a range only while the display thread is off the core: between display calls and
  while a call waits for the GPU (event query or frame slot). With `perf_log` the first timing line ends with a `lists`
  part: the ranges per frame each recorder took and `helper waits` (share of those frames where the render thread
  waited for a helper after its own ranges, its wait in ms per frame and the longest); the second line's `cpu` part
  gives the helpers' CPU time as `list3` and `list2`.
- Hang watchdog: when the game thread produces no frame for 5 s (again 30 s later if the stall lasts), it logs the
  thread states, the held mutexes and the guest threads' waits; the report takes no lock and allocates nothing. Each
  report line goes at once to `ur0:data/NFSCVITA_watchdog.txt` on the internal storage, and the whole report to the
  log and to `ux0:data/NFSCVITA/freeze.txt` (appended) at its end, written by a thread of its own so that a hung
  memory card never holds up the watchdog (skipped while a log write has been stuck for 1 s or that thread is still
  writing the previous report). The line when frames come again goes to the log only. Reports start with the session
  marker of the first log line (version, build id and the local date and time the game started), as do crash
  reports; the screen below starts with the version and build id. The first 4096 bytes of that file are a heartbeat
  rewritten every second: beat count, time, frames, time since the last frame and the oldest file call in progress
  (log writes, game file opens, reads, seeks, writes and closes), then the CPU time our threads used since the
  previous beat, summed by the core of each thread's affinity (threads allowed on several cores apart) and per thread
  (kernel name, core or `*`, ms; guest threads are named `guest_<id>_<kind>`); once no frame came for 1 s, also every
  thread's kernel state and the object it waits on (kind, name, owner). When no heartbeat has ended for 3 s, a thread
  that makes no file call shows on the display, once a second with a paint count: the time without a heartbeat, what
  the watchdog thread is doing and for how long, the file calls in progress and every thread with its state,
  priority, core, CPU ms in the last second and the object it waits on (2 MB of CDRAM, taken at the first paint).
- Fault handler: handlers for data aborts, prefetch aborts and undefined instructions through the kernel plugin
  kubridge (v0.3.1, `ur0:tai/kubridge.skprx` under `*KERNEL`; without it the log says crash reports are off and the
  game runs as usual). On a fault the faulting thread writes, without the heap or any lock, a `[fatal] fault:`
  report: thread id and name, pc, lr, sp, r0-r12, cpsr, d0-d31, DFSR/IFSR decoded with DFAR/IFAR, pc and lr as ELF
  addresses (`ELF = address - offset`, printed at start and in the report), the code words at pc, our code addresses
  on its stack, and for a thread that runs game code its guest thread, guest registers as last stored, last shim call
  and the game code addresses on its guest stack. It appends the report, headed by the session marker, to
  `ux0:data/NFSCVITA/crash.txt` (never truncated; the file exists only after a crash: until then the handle opened at
  start is the empty work file `.crash.tmp`, renamed once the report is in it; a report left there is moved to
  `crash.txt` at the next start) and writes it to the log, then lets the fault end the process as before.

## Native code, threading and diagnostics

| Key | Default | Effect |
|-----|---------|--------|
| `tty_log` | `0` | `1` also writes the log to the console (it blocks when no host reads the console) |
| `render_phases` | `0` | with `perf_log`: `1` times the render thread's steps for each Direct3D frame. Every 5 s a `perf: render steps` line gives ms/frame and max of `resolve`, `plan`, `programs` (shader program lookup and creation), `sort`, `record` (command lists, helper waits included), `scenes`, `present` (present scene, system dialog), `queue` (display queue), `report` (perf counters and the perf lines the render thread writes) and the time `between` loops; the shader programs and render targets created; the frames whose render start came over 50 ms after their submit, and the latest one with the steps of the loop before it that its wait covers (and `between`: after that loop), that loop's wall and CPU time; then the log's lines, file writes (time, longest) and log lock waits of all threads, the lines a full queue left out, failed writes with the last error code, the most text queued, and the text queued now with how long none of it has been written |
| `perf_log` | `0` | `1` logs a performance line every 5 seconds (on by default with `bench=1`). The periodic perf lines go to a log writer thread on cores 0-2 (one line a write), so the threads that log them never wait for the memory card. Its `game pools` line ends with the track streaming pool: `track` size/used/peak in KB without the car pool, its largest free block, the car pool, the sections that did not fit (out of memory), and totals since start of the least recently used sections unloaded to make room (with their KB), the sections of the current streaming list thrown out to make room (jettisons), and the calls that make room in the pool (make space). A `perf: serial` line gives the race frames' serial part (from the end of the frame's first wait for the display call to the start of the next call) per frame: total, without and with early barriers, max, and its parts (the barrier's drain: `events` `releases` `frees` `sections`; the deferred updates `anim` `world` `render` `camera`; `post` (MainLoop from the first flush to FEManager::Update), `filecallbacks`, `frontend`, `start` (section list copy)), then the barriers game code in the `post` and `frontend` parts passed with no display call running, by site and count (each would wait if a display call ran beside it), and the display thread's waits for FEManager::Update. Early barrier sites outside the game's code are replaced by the first code address above them on the stack, with 0x80000000 set. A `perf: over 50: N of M periods (presents over 50 ms P)` line puts every race/roam display-to-display period over 50 ms of the interval in one class and gives count, ms and max per class; P is the presented frames over 50 ms (the benchmark's measure). Display-led when the call before it took 40 ms or more and the game thread reached its barrier less than 5 ms after the call ended (`gpu query`, `gpu query render late` when the waited frame's render started over 15 ms after its submit, `front end lock` = FEngine::Render's wait for the execution lock, `front end`, `envmap`, `main`, `other`), else game-led by its largest part (`early barrier`; `serial loading` = the serial part's loading pieces: section activation steps, deferred resource service and file callbacks, ServiceNonGameState; `serial` = the rest of the serial part over 4 ms; `updates` = deferred updates; `window loading` = loading beside the display call; `sim catch-up` with 3 or more steps; `sim`; `other`). The slow frames line's display records add `felock` (that lock wait) inside `hud`. The car reflection cube line is `perf: envgpu` |
| `watchdog_detail` | `0` | `1`: the heartbeat area is 8192 bytes and every beat also lists every thread's state, priority and wait object, and the file calls that ended since the previous beat (writes, reads) with how long ago the last write and the last read ended, so the last beat before a freeze shows what each thread was doing. The watchdog screen buffer (2 MB CDRAM) is taken at start, the screen is shown before its thread queries (a query that never returns still leaves the first lines), and while it is up the display queue does not show the game's frames, so it also appears when the game still renders but the heartbeat write is stuck; the game's frames show again after the next heartbeat. Diagnostics only |
| `watchdog_crumbs` | `0` | `1`: hang evidence that needs no kernel query of another thread. The display thread keeps plain-store breadcrumbs (call count and start, pass, the frame renderer's last GPU wait step) and the game thread its last display barrier (site, early or normal). The heartbeat area is 8192 bytes; every beat 1 s or more without a frame is first written with a stall probe: the display call and pass, the display thread's last shim call, its guest registers as last stored (4 reads 5 ms apart), game code addresses on its guest stack, the game thread's last barrier, the preemption points guest code reaches in 100 ms (host addresses; ELF = host - `probeGuest at` + the ELF address of `WinApplication::probeGuest`) and the guest pages whose sampled word changed since the previous stalled beat (one word per 4 KB); then the beat is written again with the thread queries. Diagnostics only |
| `heap_owners` | `0` | `1`: counts the host heap (C library heap: malloc and operator new) by allocation site, the caller's address. Blocks under 256 bytes are not counted; each counted block gets an 8-byte header (the counted totals include it). After every perf `guest memory in use` line, a `host heap owners:` line gives the counted KB and blocks, the change since the previous line, the 10 largest sites by live KB as `ELF caller KB/blocks change` and up to 4 more sites that grew most. Resolve a caller with addr2line on the ELF. Blocks from before the configuration is read are not counted. Costs an uncontended lightweight mutex per allocation and free |
| `fault_test` | `0` | 10 s after the first race frame the game thread makes a data abort (`1`, store to 0x10), an undefined instruction (`2`) or a prefetch abort (`3`, call to 0x8), to check the fault handler (needs kubridge) |
| `pgo_interval` | `30` | instrumented build only: seconds between profile writes from the `pgo_writer` thread; `0` writes the profile only at a clean exit (`bench_exit=1`) |
| `serial_detail` | `0` | with `perf_log`: `1` runs each deferred sim update (anim, world, render, camera) as its body's callees in the same order, with the same arguments, return addresses and stack positions, and times each: a `perf: deferred` line every 5 s gives ms/frame of CAnimScene (`animscene`), Props::Animation::Pose (`animprops`), PrepareWorldTimestep, ICEManager::Update, WorldBodyConn and WorldEffectConn::FetchData (`bodies`, `effects`), DynamicSurface::Update, SmackableRender_Service, CAnimPlayer::UpdateTime, EmitterSystem::Update, VehicleRenderConn and VehicleFragmentConn::FetchData (`vehicles`, `fragments`), CameraAI::Update and Camera::UpdateAll, then the same split of the interval's slowest frame with its update count; a `perf: vehicle parts` line after it gives ms/frame and calls/frame inside the replayed updates of CarRenderConn::UpdateParts, BuildRenderMatrix, UpdateSteering, UpdateTires (with its TireState::UpdateWorld, DoFX and DoSkids as `tireworld`, `tirefx`, `tireskids`), UpdateRoadNoise, UpdateBodyAnimation, UpdateEngineAnimation, UpdateRenderMatrix, UpdateEffects, every AcidEffect::Update (`acideffects`, from the emitter system and the cars), the spawned particles' world hit tests (`particlehits`, inside them) and UpdateCameraMovers |
| `shadow_hudwalk` | `0` | `1` plans each outermost front end render tree walk call (RenderGroup and RenderObject, which run natively) natively (without its context calls), runs the translated code and compares the planned stores (render list entries and count, context counter, the objects' and groups' context words) and the result register; the first 16 differences are logged and the benchmark summary gives a `shadow_hudwalk` line with the counts. Each call is planned again after the translated run (with the count and counter from before it); when the two plans differ, the sim changed a HUD object during the call (visibility, size, script) and the call is counted as changed, not compared |
| `shadow_fatline` | `0` | `1` plans each HUD line mesh fill natively, runs the translated draw and compares its vertices, vertex total and strip count; the benchmark summary gives `shadow_fatline: N calls compared, D differ` and the first differences are logged. The native draw leaves the fill to the GPU (map-space points in a static vertex buffer, one triangle list); the benchmark summary gives `fatline gpu: N calls, M drawn from map-space points, B mesh builds, F CPU fills for the draw state` |
| `shadow_boundary` | `0` | `1` plans each nearest boundary lookup natively without its list move, runs the translated lookup and compares the boundary, its distance and the list front; the benchmark summary gives `shadow_boundary: N calls compared, D differ` and the first differences are logged |
| `shadow_mixer` | `0` | `1` runs each engine sample read (0x537310: engine block decode and 16-bit conversion) translated first, then natively from the same memory, and compares the registers, the decoder object, the argument slots and the output; the benchmark summary gives `shadow_mixer: N calls compared, D differ` (slow) |
| `shadow_banklib` | `0` | `1` runs each call of the sound library functions the recompiled bank code calls (control tables, envelopes, oscillators, glides, triggers, counters) translated first, then natively from the same memory, and compares eax and the memory it writes; the benchmark summary gives `shadow_banklib: N calls compared, D differ` and the first differences are logged (slow) |
| `shadow_roadnav` | `0` | `1` runs each call of the native road navigation functions (spline tension pass, smoothing system, smoothing pass, occluded position update, road cookies, best line curvature, closest road point passed) translated and native on the same memory and compares registers, x87 stack and written memory (the occluded position update calls its guest callees in both runs); the benchmark summary gives `shadow_roadnav: N calls compared, D differ, K in NaN sign or payload only` and the first differences are logged (slow). Shadow compares leave out the x87 status word, which no caller reads after a call |
| `shadow_physics` | `0` | `1` runs each call of the native car physics functions (the simple suspension's wheel forces with its tire update) translated and native on the same memory (the suspension, its wheels, the chassis state and the rigid body's force accumulators restored in between) and compares the registers the callers read, the x87 stack and that memory; the benchmark summary gives `shadow_physics: N calls compared, D differ, K in NaN sign or payload only` and the first differences are logged (slow; callees outside that memory run twice, except that a call whose translated run changed a wheel's surface or deleted a surface collection is not repeated: those count as `T translated only`) |
| `shadow_wheel` | `0` | `1` runs each call of the native wheel position update (`Wheel::UpdatePosition`, `0x6c73a0`: wheel world position, contact velocity, ground probe, surface) and world position update (`WWorldPos::Update`, `0x817090`) translated and native on the same memory (the wheel or position, the ground plane and the argument area restored in between) and compares the registers the callers read, the x87 stack and that memory; the benchmark summary gives `shadow_wheel: N calls compared, D differ, K in NaN sign or payload only, T translated only` (slow; the face search runs twice; a call without a collider (world face search) or a wheel update whose translated run changed the wheel's surface or deleted the surface collection it held is not repeated and counts as translated only) |
| `shadow_vehleaf` | `0` | `1` runs each call of the native leaf functions of the car render update and the Attrib lookups: bSin (`0x46dc30`), bATan (`0x46dfd0`), VU0_Atan2 (`0x6063e0`), the clamped ramp (`0x401fb0`), the z rotation matrix (`0x70e290`) and the matrix rotations about y and z (`0x70e3a0`, `0x70e460`, the product still through D3DXMatrixMultiply), and Attrib's layout data, hash slot, collection lookup, Collection::GetData and Instance::GetAttributePointer (`0x462b60`, `0x462dc0`, `0x4633d0`, `0x463480`, `0x463a80`), translated and native on the same memory (the argument area and the output matrix or collection slot restored in between) and compares the registers the translated code hands back, the x87 depth and st0 and that memory; nested calls stay translated on the translated side; the benchmark summary gives `shadow_vehleaf: N calls compared, D differ, K in NaN sign or payload only` and the first differences are logged (slow; the matrix rotations' products run twice) |
| `shadow_steering` | `0` | `1` runs each native AI steering step (`AIVehiclePid::OnSteering`, `0x431700`: heading errors, PID error records, gain tables, steering clamp) translated and native on the same memory (the AI, its PID errors with their value rings, its steering controller and the controller's averaging windows restored in between) and compares the registers the callers read, the x87 stack and that memory; the benchmark summary gives `shadow_steering: N calls compared, D differ, K in NaN sign or payload only, T translated only` (slow; the virtual getters run twice; a step that took the base AI steering path or returned before the heading errors is not repeated and counts as translated only) |
| `shadow_collision` | `0` | `1` runs each collision triangle gather (`WCollisionMgr::GetTriList`, `0x813290`: instance spheres, strip triangles, the list append) translated, then native into host memory, and compares the triangles the translated code appended and eax/esp; the benchmark summary gives `shadow_collision: N calls compared, D differ, K in NaN sign or payload only` (slow) |
| `shadow_feng` | `0` | `1` runs each native front end and HUD object update (scripts, groups, key tracks) that makes no guest call (no script messages, chained or looping script end, list, group or movie object, mouse offsets or quaternion slerp) translated and native on the same memory and compares registers, x87 state and written memory; the benchmark summary gives `shadow_feng: N calls compared, D differ` and the first differences are logged (slow) |
| `fx_profile` | `0` | with `perf_log`: `1` tags the display thread's layer (game code, the flush's own code and the translated code it calls, the native renderer's state writes, commits, draws and begin/end, the D3DX setters, CommitChanges and Begin/End, Direct3D state, draw and other calls, D3DX maths, other lock-free shims, shims that take the execution lock), its display pass and its Direct3D/D3DX shim, and samples them on a thread of its own while a display call runs. Every 5 s: `perf: fx layers` (the call's wall time split into running and not running, then ms per call by layer), `perf: fx passes` (ms per call by pass with its four largest layers), `perf: fx shims` (the 16 shims with the most samples: ms and calls per call) and `perf: fx counts` (per call: native compact and finished draws, device draws, native and effect commits, those that walked their commit list, the entries walked, constant uploads, effect Begins and states saved, numeric parameter sets, those that set the value held and those left unmarked (not uploaded again), setConstants calls and registers recorded, shims). Shims are tagged only in overlapped display calls. For diagnosis; it costs the sampler's core a little and the display thread a store per tagged call |
| `shadow_same_skip` | `0` | `1`: at each effect draw and native renderer draw, every constant of the pass whose registers are taken to hold its parameter's current value (unchanged version, registers not written since its upload; a numeric set that leaves the parameter's bytes as they were does not mark it changed) is compared with the registers its parameter gives now; the first 16 differences are logged, and a count line every 200000 constants |
| `shadow_d3dx_direct` | `0` | `1`: the import thunks of D3DXMatrixMultiply, D3DXVec4Transform and D3DXVec3Transform and the game's six wrappers around them (0x70e040, 0x70e060, 0x70e080, 0x46efb0, 0x46efd0, 0x46efe0), which call the D3DX function directly, each run their translated body (whose results stay), then the direct path on a copy of the registers with the output as it was, and compare eax, ecx, edx, ebx, esp, ebp, esi, edi, the x87 depth and the output bytes; the first 16 differences are logged, and a count line every 200000 calls |
| `shadow_gxm` | `0` | `1`: every uniform block of a precomputed draw (copied into the uniform buffers directly where a start-up check shows the library would store it unchanged) is also written through the library and every cached texture descriptor (kept per frame and recording thread) made anew and both compared; every 600 frames the log gives `shadow_gxm: N uniform blocks compared, D differ; T texture descriptors compared, E differ` with the states built and kept and the descriptors cached and made (slow) |
| `shadow_vp6` | `0` | `1` runs both movie decoders (native and the game's own translated one) on every frame and logs any difference, with the colour conversion on the CPU (slow) |
| `display_census` | `0` | records which guest memory the parts of a race frame write and writes `census.txt` to the data folder: `1` per part of the frame, `2` also per sim update, `3` the display call's reads (census build only), `4` conflicts between the overlapped display call and the game thread (census build only): the first 64 are logged, all go to `census.txt` every 60 calls and at race end with the writing and reading code and malloc allocation sites (the writes of MainLoop's FEManager::Update count only against the display reads before the front end layer's wait for it, and the reads after that wait only against the writes after the update). Modes 1-3 run the display calls in turn with the game thread. The census build (`tools/build.ps1 -Census`) has a 220 MB guest heap |
| `display_census_interval` | `120` | frames between two sampled race frames with `display_census` |
| `bench` | `0` | `1` starts a benchmark (below) instead of the menus, without a profile: the save is neither read nor written |
| `bench_mode` | `race` | `race`: the race benchmark; `roam`: the free-roam benchmark |
| `bench_race` | `mu.1.1` | race of the race benchmark, by its event ID (`mu.1.1` is a circuit) |
| `bench_laps` | `2` | laps of a circuit, 1-10 (race) |
| `bench_opponents` | `7` | AI opponents, 0-7 (race) |
| `bench_traffic` | `100` | traffic density in percent, 0-100 (roam); `100` is the game's free-roam density, `0` no traffic |
| `bench_cops` | `1` | `0` turns the cops off (roam) |
| `bench_no_bust` | `1` | roam with the cops on: the player's car is never arrested. On each AI update of the car the bench calls the game's own Game_PreventPlayerBeingBusted (0x6516D0), which sets every pursuit's busted timer back to 0. Pursuits go on as before; with `0` arrests end a long roam (back to the front end, and enough of them impound every car) |
| `bench_seconds` | `0` race, `60` roam | ends the measurement after this many seconds (race: `0` ends it at the finish; roam: `0` means 60) |
| `bench_exit` | `0` | `1` quits the game after the summary |
| `bench_capture` | (none) | bench seconds (as in the `bench:` log lines, from the start), separated by commas, at which the next frame shown is written to `ux0:data/NFSCVITA/capture/<race or roam>_<tenths of a second>_t1.ppm` (960x544 binary PPM, as displayed) |
| `bench_capture_turns` | `0` | `1`: each capture is three consecutive frames, the first and third drawn without the GPU transform (the CPU computes every transform product) and with the HUD line mesh filled on the CPU, the second as usual, `<race or roam>_<tenths>_a/_b/_c.ppm`; the first and third show the scene's own change over two frames |

Race benchmark: `bench=1` starts a quick race without traffic or cops, in the `viper` driven by the AI, with a fixed
random seed. A `bench: summary` line in the log gives the fps, the average, 99th percentile and longest frame time,
the frames over 33.4 ms and 50 ms from the end of the countdown, and the guest memory peak. Its `gpu` part gives the
GPU time per frame (average, 99th percentile, longest, frames over 33.4 ms) from the display callback: the time from
the later of the frame's last scene submission and the previous frame's completion to its own completion, counted for
the frames the GPU finished more than 1 ms after the previous frame's display wait ended (so the count drops when
the GPU keeps ahead of the display).

Free-roam benchmark: `bench=1` with `bench_mode=roam` starts free roam in the city without the menus and without a
save, in the `viper` driven by the AI, with traffic and cops and a fixed random seed. The AI follows the road and
drives to road nodes connected to it 1.5-2.5 km away (the first one 0.5-1 km, asked for once the car moves or after
15 s) and takes a new one on arrival; a lost
path is requested again up to 3 times, a path search over 5 s is given up for a new target; a car that stays within
15 m for 12 s is put back on the road.
The measurement starts when the car has moved 20 m (or after 60 s in the world) and runs for `bench_seconds`. The
`bench: summary` line has the race benchmark's fields and then the distance driven, the track sections loaded while
measuring, the targets (reached, without a path, path lost), the path requests and the stuck resets.


## Profile-guided optimisation (clang)

1. `tools/build.ps1 -Compiler clang -PgoGenerate` builds the instrumented game into `build-release-pgogen`. Its
   profile runtime is compiler-rt's for the compiler's version (downloaded, or `NFSC_COMPILER_RT`) with the Vita
   platform file of [psp2-tooling](https://github.com/Grarak/psp2-tooling) (`pgo/InstrProfilingPlatformVita.c`,
   downloaded at the commit pinned in `cmake/pgo-runtime.cmake`).
2. Install it and run the race benchmark (`bench=1`). The game writes `ux0:data/NFSCVITA/nfsc.profraw` every
   `pgo_interval` seconds (default 30; `0` writes only on a clean exit, so use it with `bench_exit=1`) and on a clean
   exit (to `nfsc.profraw.part`, then renamed); fetch it after the race.
3. `llvm-profdata merge -o race.profdata nfsc.profraw` with the `llvm-profdata` of the same LLVM release.
4. `tools/build.ps1 -Compiler clang -PgoUse race.profdata` builds the optimised game into `build-release-clang`.

Record again after a generator change: changed functions lose their profile. Internal functions are keyed by the
source path of the worktree that built the instrumented game; build the optimised game in the same folder, or
rewrite the paths (`llvm-profdata merge --text`, edit, merge back).
