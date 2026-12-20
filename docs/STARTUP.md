# Startup timing and where the time goes

Bandit Launcher records every launch it starts in `startup_timing.txt`, in the
same log directory as `mc_launch.log`:

```
LocalAppData\Microsoft.MicrosoftEdge_8wekyb3d8bbwe\LocalState\logs\current\startup_timing.txt
LocalAppData\BanditVault.Launcher_r9d4qta1rpjdr\LocalState\logs\current\startup_timing.txt
```

The file is appended, one section per launcher session and one block per Play
press, and each line is written **as the mark happens**. A launch that hangs or
dies still leaves the record of how far it got, which is the case a report written
at the end would lose.

```
==== session 2026-12-20 10:41:03  launcher start ====
launcher ready                                     1886 ms   +1886 ms
---- launch: play ----
play pressed                                       4203 ms   +2317 ms
profile resolved                                   4231 ms     +28 ms
runtime verify start                               4233 ms      +2 ms
runtime verify done                                5210 ms    +977 ms
classpath built                                    5240 ms     +30 ms
jvm preload                                        5251 ms     +11 ms
jvm create start                                   5390 ms    +139 ms
jvm created                                        6802 ms   +1412 ms
loader artifacts ready                             6870 ms     +68 ms
main invoked                                       6890 ms     +20 ms
game bootstrap                                     9021 ms   +2131 ms
modlauncher start                                  9350 ms    +329 ms
mod discovery                                      9877 ms    +527 ms
mod list ready                                    11204 ms   +1327 ms
data freeze                                       18440 ms   +7236 ms
resource reload                                   27902 ms   +9462 ms
texture atlases                                   34120 ms   +6218 ms
main menu ready                                   39880 ms   +5760 ms
```

The numbers above are an example of the shape, not a measurement of your console.
Run the build, press Play once, and read your own file.

## What each mark means

| Mark | Written by | Meaning |
| --- | --- | --- |
| `launcher ready` | launcher | Log directory ready, event loop about to start |
| `play pressed` | launcher | Play accepted; everything below is launch cost |
| `profile resolved` | launcher | Active profile and its target read from disk |
| `runtime verify start` / `done` | launcher | Runtime manifest check (see below) |
| `classpath built` | launcher | Loader jar + manifest libraries + client jar collected |
| `jvm preload` | launcher | `jvm.dll` and its dependencies loaded |
| `jvm create start` / `created` | launcher | `JNI_CreateJavaVM`: heap reserved, JIT and GC threads up |
| `loader artifacts ready` | launcher | NeoForge patched client / srg jars present or generated |
| `main invoked` | launcher | `net.neoforged.fml.startup.Client.main` called |
| `game bootstrap` … `main menu ready` | log watcher | Milestones the game itself prints in `latest.log` |

The last group comes from the game's own log, so it needs no mod and cannot
perturb the run: the tailer the launcher already runs for the launch screen looks
for the loader banner, mod discovery, the mod list, the data freeze, the resource
reload, the atlas stitch and the sound engine start.

If a mark never appears, that phase is where the launch stopped.

## The runtime verification cache

`EnsureRuntimeDownloads` used to hash **every** file of the runtime manifest on
**every** launch — a 1.21.1 install is a few thousand files and several hundred
megabytes of assets, read from LocalState one at a time before the JVM even
started.

Now the launcher keeps `LocalState\.verified\<targetId>.tsv`:

```
verifyIndex=1 stamp=<sha1 of the download manifest>
libraries/foo.jar	123456	133500000000000000	<sha1>
assets/objects/ab/abcdef...	4321	133500000000000000	<sha1>
```

A file is trusted without reading it only when **all** of these hold:

* the stamp line matches the current manifest (a new build invalidates everything),
* the file still has the size recorded,
* the file still has the write time recorded,
* the recorded sha1 is the one the manifest asks for.

Anything else is hashed again, and the entry is rewritten. A missing, unreadable,
truncated or foreign index is ignored and the launch falls back to hashing
everything, so a damaged cache can only make a launch slower, never wrong. The
"Repair downloads" menu entry forces the full hash pass on purpose.

The hash pass itself now runs on several threads (one per core pair, capped at
eight) and reports progress from the launch thread, so the screen keeps updating.

## What else changed for launch time

* **Bundled artefacts are copied only when they differ.** The packaged NeoForge
  client artefacts (`runtime\libraries`) and the bundled loader mods were being
  rewritten into `LocalState` on every single launch, unconditionally — the srg
  jar, the patched client and the mappings included. Both now go through the
  size-plus-timestamp sync: the first launch after an update copies, the rest do
  not.
* **Heap committed up front.** `-Xms` went from 512M to 2G with `-Xmx3G`
  unchanged. A 100 mod pack allocates most of its heap while NeoForge registers
  blocks, items and models, and G1 was growing the heap in steps during exactly
  that window.
* **`-XX:+ParallelRefProcEnabled`** so reference processing during class and mod
  loading does not run serially on one thread.
* **`-XX:+DisableExplicitGC`** because mods and the loader still call
  `System.gc()` in a few places and a full collection in the middle of startup
  costs seconds.

## The log timeline and the slowest silences

`startup_log_timeline.txt` (next to `startup_timing.txt`) holds **every line of
`latest.log` prefixed with its millisecond offset**:

```
    9021	[Render thread/INFO] Loading Minecraft 1.21.1 with NeoForge 21.1.268
   11204	[modloading-worker-3/INFO] Found mod file ...
  196626	[modloading-worker-0/INFO] Loading 123 mods:
  196640	[modloading-worker-0/INFO] ...
```

At the end of the session the launcher ranks the **largest silences** between two
consecutive lines and writes them into `startup_timing.txt`:

```
slowest silences in latest.log                   196700 ms   +0 ms
gap    5.2 s after: [modloading-worker-0/INFO] ...  196712 ms    +12 ms
gap  185.7 s after: [modloading-worker-3/INFO] ...  196740 ms    +28 ms
```

A gap is a period where the game printed nothing. That is where a lock, a socket
timeout, a class load or a jar scan lives, and the line before the gap names the
thread and the mod that was busy. The file is capped at 16 MB per launch.

## Verifying on the console without rebuilding

`LocalState\jvm_args.txt` is applied **after** the launcher's own options, so a
line there overrides them (the launcher logs `jvm_args.txt OVERRIDES the built in
heap setting` when it does). That is the knob for measuring:

```
-Xms3G
-XX:+UseSerialGC
-Xlog:gc:file=D:/gc.log:time,uptime
```

Every option is logged as `jvm_args.txt applying: ...`, so the launch log says what
was actually used.

## Reading a slow launch

1. `runtime verify done` minus `runtime verify start`: if this is large on the
   *second* launch, the index is being invalidated. Check for a `.verified`
   directory and the `Verification index loaded entries=` line in
   `mc_launch.log`.
2. `jvm created` minus `jvm create start`: JVM creation itself. On a cold start
   this is mostly reserving and committing the heap and loading `jvm.dll`
   dependencies.
3. `mod list ready` minus `modlauncher start`: mod discovery, i.e. reading 100
   jars and their metadata. This is loader work, not launcher work.
4. `main menu ready` minus `data freeze`: registries, data packs and the resource
   reload. This is the largest block on a big pack and it is Minecraft plus mods,
   not the launcher.

## 1.0.25.28: what the launch was doing during the silence

The 1.0.25.27 timeline could say **when** the launch went quiet and which line came
before the hole. It could not say **why**, because a silence is by definition a
period in which the game prints nothing. 1.0.25.28 records the missing half and
joins all of it into one file.

Everything below lands in the same `logs\current` directory as `mc_launch.log` and
is rewritten on every launch:

| File | Written by | Holds |
| --- | --- | --- |
| `startup_timing.txt` | launcher | one line per phase mark, appended mark by mark (1.0.25.27) |
| `startup_log_timeline.txt` | launcher | every `latest.log` line with its millisecond offset (1.0.25.27) |
| `startup_profile.txt` | diagnostic agent | per-thread stacks, sampled every 100 ms |
| `jvm_gc.log` | HotSpot | GC pauses and safepoints with their uptime stamp |
| `jvm_classes.log` | HotSpot | every class load, and the jar it came from |
| `startup_gap_report.txt` | launcher | the four traces joined: each silence, with evidence |

### The sampler

`diagnostics\StartupProfiler.java` ships inside the agent jar the launcher already
loaded for the temp-directory probe, so it costs no extra `-javaagent` and it is the
first thing that exists in the JVM, before ModLauncher reads a single jar.

It walks every live thread ten times a second and records two frames per sample: the
top frame, and the first frame that is not JDK plumbing. That second one is the
point — for a thread parked in `Unsafe.park` the JDK frames say nothing, while the
frame below them names the class that asked for the wait. Stacks are de-duplicated
into a table, so 3000 ticks of a 30 thread JVM stay in the low megabytes.

It is deliberately inert with respect to what it measures:

* it never loads a class, so it cannot initialise a mod, trigger a mixin or reorder
  the class loading it is measuring;
* it is one daemon thread at `MIN_PRIORITY`, it stops after 360 seconds (or when the
  VM shuts down) and it writes its own cost into the report footer;
* the cost is real and measurable: a stack sample is a stop-the-world VM operation,
  roughly 1–3 % of the startup on this pack. The report prints the milliseconds it
  spent inside the VM, and the protocol below says how to subtract it.

### The JVM traces

Two `-Xlog` files, both in `logs\current`:

```
-Xlog:gc*,safepoint=info:file=<LocalState>\logs\current\jvm_gc.log:uptime,level,tags
-Xlog:class+load=info:file=<LocalState>\logs\current\jvm_classes.log:uptime
```

`gc*` plus `safepoint` separates "the JVM stopped the world to collect" from "the
JVM stopped the world for something else". `class+load` records the source of each
class, which is what turns "18 000 classes loaded during the hole" into "12 000 of
them came out of `mods/foo.jar`".

Both are written to a file rather than to stdout, so `latest.log` stays readable.
Both can be switched off without rebuilding, because `jvm_args.txt` is applied after
the launcher's own options:

```
-Xlog:class+load=off
-Xlog:gc*=off
-Dbanditvault.profile.seconds=0
```

`-Xlog` settings add up, so `=off` disables that one trace and leaves the others
alone. HotSpot accepts a Windows path in `file=` (the drive colon is handled in
`LogConfiguration::parse_command_line_arguments`) and a path it cannot open is a
warning on stderr, never a failed launch.

### The stall dumps

A silence of eight seconds or more during the startup now triggers a full Java
thread dump while the silence is *happening*, written into `mc_launch.log` with the
silence length and the line before it:

```
Java thread dump begin: startup silent for 37.9 s after: [main/INFO] [mixin/]: Compatibility level JAVA_21
```

At most twelve of them, at least twenty seconds apart, and only during the first
eight minutes. Each one is a `getAllStackTraces` safepoint, which is why they are
rationed; the existing periodic dumps are unchanged.

### The gap report

`startup_gap_report.txt` is the deliverable. For every silence over one second —
plus a named window for mod construction, from `Loading N mods:` to `Freezing data` —
it prints the lines around the hole, the sampled thread share, the top frames, how
many classes were loaded and from which jars, how much of the window was GC and
safepoint time, and one verdict line built from those numbers:

```
== window 1: 182.4 s (offset 41000 -> 223400) ==
before: [modloading-worker-0/INFO] [ne.ne.fm.lo.mo.ModLoader/LOADING]: Loading 124 mods:
after : [modloading-worker-1/INFO] Freezing data
threads: modloading-worker-0 41.2% | modloading-worker-1 22.7% | main 6.1% | ...
  38.2% net.minecraft.core.Registry.register(Registry.java:412)
  ...
classes: 21403 loaded in the window from foo.jar 8213, bar.jar 3321, baz.jar 1204
gc: 41 pauses, 2311 ms total, worst 132.0 ms (1.2% of the window); safepoints 5123, 4210 ms stop-the-world
verdict: dominant "modloading-worker-0" (RUNNABLE, 41.2% of the samples) at Registry.register(Registry.java:412) (38.2%)
```

The verdict never names a mod from its name. It names a frame, a thread, a jar and a
number, and those are the things a conclusion is allowed to be built on.

The report is written twice: five seconds after `main menu ready`, when the startup
is over and the game is idle, and again when the session ends. If the launch dies
before the menu appears, the one from the previous launch is still there.

### Measuring against 1.0.25.27

The traces cost something, so the comparison needs two runs:

1. Install the package, launch once and press **Play** with every trace on. Wait for
   the main menu, then leave the game normally so the report is written a second
   time. Keep `startup_gap_report.txt`, `startup_timing.txt` and `mc_launch.log`.
2. Add the three switches above to `LocalState\jvm_args.txt`, launch again and note
   `main menu ready` in `startup_timing.txt`. That number is the like-for-like
   comparison with 1.0.25.27; the difference between the two runs is the cost of the
   instrumentation, and the report's footer states the sampler's own share of it.
3. The phases to compare are `mixin java 21` → `launch target` (the 37.9 s hole),
   `lwjgl backend` → `narrator loaded` / the first mod UI line (the 32 s graphics
   hole) and `mod construction` (the ~188 s block).

`startup_gap_report.txt` is the only file needed to answer "where did the 188 seconds
go". `mc_launch.log` is needed for the full stacks of the stall dumps.
