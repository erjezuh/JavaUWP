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
