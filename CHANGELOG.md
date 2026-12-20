# Changelog

Notable changes to Bandit Launcher. Nightly packages are numbered by build revision rather than by release, so entries here are dated.

## 2026-12-18

### Fixed

**The runtime was hashed in full on every launch.** Before the JVM is created, `EnsureRuntimeDownloads` verified the whole download manifest by re-reading and re-hashing every file: a 1.21.1 install is a few thousand files and several hundred megabytes of assets, one file at a time. The check now keeps a `LocalState\.verified\<target>.tsv` index with the size, write time and sha1 confirmed for each file, trusts an entry only while the manifest stamp, the size and the write time still match, hashes anything else again and falls back to a full pass when the index is missing or damaged. The full pass itself is now spread over several threads instead of one.

**Bundled artefacts were rewritten on every launch.** The packaged NeoForge client artefacts (srg jar, patched client, mappings) and the bundled loader mods were copied into `LocalState` unconditionally at every start, overwriting files that had not changed since the last one. Both now use the size-plus-timestamp sync that the rest of the seed already used.

**One click of the wheel moves one hotbar slot again.** The notch reached the game twice: `mouse_support` forwards the wheel inside the same frame it uses for movement, and the `CoreWindow` pointer event raised for that same notch was still turned into a second scroll callback, so every detent scrolled two slots. The shell pointer wheel is now used only while no mouse has reported in — the same rule the cursor position already follows — and the shim's own GameInput reader, which runs when the DLL has no device, counts as a mouse too.

**The mouse no longer goes to sleep after a few idle seconds.** `MouseCompanionActive()` in the GLFW shim — and the identical test in the launcher — was a three second window over the last input tick, and that one boolean gated cursor positions, button events, the cursor-enter callback and the visible pointer. Resting the mouse for a moment therefore looked to Minecraft exactly like a mouse that had left the window: it released the grab, and only a click inside the window took it back. The launcher behaved the same way, hiding the pointer and re-seeding it in the middle of the screen on the next sample. Both now treat a mouse that has ever reported in as present for the whole session, and the shim only falls back to the shell pointer position while no mouse has ever reported.

**Opening a menu or the inventory no longer throws the cursor across the screen.** Entering menu mode derived the shim cursor position from the captured gameplay position, which is an unbounded running total of deltas, so the first menu frame dropped the pointer into a corner. On top of that, absolute `CoreWindow` pointer positions kept arriving on every click and teleported the cursor to wherever the shell thought the pointer was. The menu cursor now keeps the position it had when it was last used, and shell pointer positions are ignored as soon as a mouse is feeding the shim.

**Importing a modpack no longer demands the exact loader build the pack lists.** The importer compared the pack's `dependencies.neoforge` (or `forge`/`fabric-loader`) with the loader revision stored in the profile and refused the pack with "Pack target does not match the selected profile" whenever they differed by a single patch. That is almost always the case: the launcher ships one fixed loader build per Minecraft version (1.21.1 is NeoForge 21.1.268), and packs are published against whatever build existed the day they were made. The pack is now accepted as long as the **Minecraft version** and the **loader family** match, and the import message reports which build the pack lists and which one it was installed on. A pack for another Minecraft version or another loader is still refused, now with a message that names both sides. The same code path serves the Remote Files import page, which now shows which profile and target the pack lands in, hides the upload form on Vanilla, and prints the loader note in the result.

**Only the launcher cursor is left, in game too.** The console shell paints its own arrow over the app and puts it back on every focus change, so a small white pointer showed up next to the launcher one and, now and then, over the game while the mouse was captured. `ICoreWindow::put_PointerCursor(nullptr)` is now applied in `App::SetWindow`, on every activation and while the window becomes visible again, and the GLFW shim re-applies it every frame: hidden while the game holds the cursor, hidden in menus where the shim draws its own pointer, and restored only when nothing else would draw one. The only place where the console arrow comes back is under the on-screen keyboard, which is a system overlay the launcher cannot draw over.

**The mouse wheel scrolls, it no longer jumps to the end of the menu.** One wheel detent reaches the app as `WHEEL_DELTA` (`120`), the menus read that number as 120 notches and applied all of them in the same frame with a `* 3` row multiplier, so one flick landed on the last row. Wheel values are now normalised to detents once, in `MouseMailbox` (so the launcher and the game speak the same unit), and every menu takes at most two notches per frame with the remainder carried to the next one instead of being flushed at once.

**The cursor updates at the frame rate instead of about 40 times a second.** Each launcher screen slept a fixed 16 ms *after* `Present(1, 0)` had already waited for the next vblank, which both added a frame of latency and pulled the loop below 60 fps. The screens now sleep only the remainder of an 11 ms interval, so the swap chain paces them and every presented frame carries a fresher mouse sample.

### Added

**The launch now records what the JVM was doing while it printed nothing.** 1.0.25.27 could rank the silences in the startup log but not explain them, because a silence is exactly the period in which nothing is printed. Three traces are now taken during the launch and joined into `startup_gap_report.txt`, next to `mc_launch.log`:

* `startup_profile.txt` — a sampler that ships inside the diagnostic agent the launcher already loads, so it exists in the JVM before ModLauncher opens a jar. It walks every live thread ten times a second and keeps the top frame plus the first frame that is not JDK plumbing, which is the one that names the class that asked for a wait. Stacks are de-duplicated, it never loads a class (it cannot initialise a mod or reorder what it measures), it runs on a minimum-priority daemon thread for at most six minutes and it writes its own cost in the footer: a stack sample is a safepoint, so the price is a measured 1–3 % rather than a guess.
* `jvm_gc.log` — `-Xlog:gc*,safepoint=info`, so a stalled window can be told apart between "the JVM was collecting" and "the JVM stopped the world for something else".
* `jvm_classes.log` — `-Xlog:class+load=info`, every class load with the jar it came from. That is what turns "eighteen thousand classes were loaded in the hole" into "twelve thousand of them came out of `mods/foo.jar`".

`startup_gap_report.txt` joins those with the existing timeline: for every silence over one second, and for a named window covering mod construction, it prints the lines around the hole, the sampled thread share, the top frames, the class count per jar, the GC and safepoint time inside the window, and one verdict built only from those numbers — never from the name of a mod. It is written five seconds after `main menu ready` and again when the session ends. See [docs/STARTUP.md](docs/STARTUP.md).

**Full thread dumps taken during a stall instead of after it.** A silence of eight seconds or more in `latest.log` during the startup now triggers a complete Java thread dump while it is happening, recorded in `mc_launch.log` with the silence length and the line before it. Twelve at most, twenty seconds apart: every one of them is a safepoint, which is also why the periodic dumps are unchanged.

**Named marks for the three silences the console reported.** `mixin java 21`, `launch target`, `mixin java 17`, `lwjgl backend` and `narrator loaded` are now matched from the lines the game already prints, so the 37.9 s hole between `Compatibility level JAVA_21` and `Launching target 'forgeclient'`, the 32 s graphics hole and the 24.2 s mixin hole each get a named start and end in `startup_timing.txt` without a single mod being touched.

**`startup_log_timeline.txt` and the slowest silences.** The phase marks say how long a stage took; they cannot say what happened inside it. The log tailer now writes every `latest.log` line with its millisecond offset to `startup_log_timeline.txt`, and at the end of the session the launcher ranks the largest silences between two consecutive lines into `startup_timing.txt`. A mod blocked on a socket, a lock or a 40 second class load shows up as a hole with the exact line and thread before it. Phase marks also cover mod construction, unfreeze and the load events.

**Startup timing you can read after the fact.** Every launch writes `startup_timing.txt` next to `mc_launch.log`, one line per phase as it happens: launcher ready, play pressed, runtime verification, classpath, JVM preload, JVM creation, loader artefacts, main invocation, and then the phases the game itself reports in `latest.log` (game bootstrap, ModLauncher, mod discovery, mod list, data freeze, resource reload, texture atlases, main menu). The log watcher that feeds the launch screen does the matching, so nothing is injected into the game. A launch that hangs still leaves the record of how far it got. See [docs/STARTUP.md](docs/STARTUP.md).

**A writable `user.home`, and a heap that leaves room for the GPU driver.** UWP has no writable user profile, so every mod asking for `user.home` (skin and config caches) got an empty or read-only path; it now points at the game directory. `-Xms` is back to 1G: committing 2G up front was taking headroom from mesa and the driver in the 5120 MB app budget, which is where the D3DKMT failures appear on a pack that already sits at 4.2 GB. `jvm_args.txt` still overrides it per launch.

**Update every mod of a profile to the newest stable build.** The profile panel has an **Update mods** button. It hashes the jars installed in that profile, asks Modrinth's batch endpoint (`POST /v2/version_files/update`) for the newest file matching the profile's loader and Minecraft version, and falls back to the newest *release* of the project when the newest build is a beta or an alpha. The jar hashes are the key, so mods that arrived inside an imported modpack — those have no install record — are matched too, while jars Modrinth does not know (CurseForge-only or hand-built) are skipped and counted. Each candidate is downloaded to a temporary file, checked against its `sha1`, then swapped in and the previous jar and its install record removed, so a version bump never leaves two copies of the same mod in `mods`. The button reports how many mods were updated, already current, skipped or failed.

**Optional Microsoft-Edge identity for hardware mouse.** The Xbox shell only hands a physical pointer to apps it allows, and Microsoft Edge is one of them. `build.ps1 -EdgeIdentity` now produces a second package with `Identity Name="Microsoft.MicrosoftEdge"` and the matching Publisher, signed by `signing/EdgeSpoof-DevMode.pfx`, whose subject is that same publisher string. The package family name comes out as `Microsoft.MicrosoftEdge_8wekyb3d8bbwe`, which is what the experiment is about. It is a *separate app*: it never updates `BanditVault.Launcher` and never sees its LocalState, the two certificates are different, and CI publishes it as `BanditLauncher-EdgeSpoof.appx` next to the normal package. See [docs/XBOX-MOUSE.md](docs/XBOX-MOUSE.md) — including the part that says nobody has documented that the allowlist is keyed on the family name.

**The package family name printed by the build was wrong.** `ConvertTo-AppxBase32` used the RFC 4648 alphabet, but Microsoft's publisher id is Crockford base32 over the first 8 bytes of the SHA-256 of the UTF-16LE publisher string. Only the second one reproduces the well-known `8wekyb3d8bbwe`, so every package family name in the logs, the validator output and the docs was off. `BanditVault.Launcher` with `CN=BanditVault` is `BanditVault.Launcher_r9d4qta1rpjdr`.

### Fixed

**Packages install again, and updates keep their data.** Every CI build used to generate a brand new self-signed certificate because `staging\certs` is never cached, so each package was signed by a key the console had never seen. Device Portal answered an update with `0x80070005 Access denied`, and a clean install with the generic "For some reason it didn't work" dialog. Builds are now signed by the single certificate in `signing\`, publish the matching `.cer` next to every package, and stop instead of inventing a certificate when one is missing. `scripts\validate-appx-package.ps1` checks the identity, version, architecture, assets and signature of each package before it is uploaded. See [docs/SIGNING.md](docs/SIGNING.md).

**The package identity is back to `BanditVault.Launcher`.** The identity had been switched to `Microsoft.MicrosoftEdge.BanditLauncher`, a Microsoft-owned name that is not ours to use and that installs as a different app, so the data of the previous install was unreachable. The original name is restored, `Publisher` stays `CN=BanditVault`, and the version base stays at 1.0.25 so an update outranks what is already installed.

**A USB mouse now works in the launcher and in game without the relay.** Direct mouse input from GameInput was only polled while the relay was alive, so with a plain USB mouse the cursor never moved, clicks never reached a menu, and Minecraft never saw the camera. `mouse_support.dll` now owns the device and feeds the launcher and the GLFW shim through the same frames, the shim no longer reads the same mouse twice, and an idle mouse no longer flushes a held button as released.

**Mouse capture no longer teleports the camera.** While the game held `GLFW_CURSOR_DISABLED`, absolute CoreWindow pointer positions were still being pushed into the cursor position callback, so the view jumped on every pointer event. Captured mode now uses relative deltas only and keeps the overlay cursor hidden.

**Launcher clicks survive a slow frame.** The click latch required the previous frame to have seen the button up, so a press and release consumed in the same frame could be dropped, and the host state was only published after the first sample arrived.

### Changed

**The verification artifact is a single APPX.** The Edge-identity package is the one that is installed on the console, so it is the only file the CI artifact carries now; the normal-identity package is still built and validated (identity, publisher, signature, package family name) before that, it just is not published. No `.cer` and no checksum file ride along either — the certificate on the console has not changed since 1.0.25.2x, so re-importing it is not part of installing this build.

**Hard crash reports now say which launch they belong to.** The launch marker only survives when a session never reached its cleanup, so the report printed at the next start always describes an **earlier** launch. The marker carries `startedAt` and the log says so explicitly instead of leaving `phase=mod_load` next to a start that did not fail.


**Rebuilds only redo what actually changed, and an incremental verification build went from 18m37s to 3m25s.** Every compiled artefact already carried a content stamp, but each stamp hashed all of `build.ps1`, so touching the packaging code recompiled the launcher. `MC.Xbox.exe` now has its own script (`MC.Xbox\build_mcxbox.ps1`) and the Java patch stamps hash the function that builds them, so an unrelated edit costs seconds instead of a full native rebuild. `build.ps1 -Phase compile|package` splits the pipeline into stages, and each run prints a per-stage timing table that also lands in the Actions step summary. The packaged JREs are copied with `robocopy` (parallel, `jmods` skipped, unchanged runtimes skipped).

**CI caches are partitioned instead of monolithic.** The single 4.2 GB cache that mixed downloaded game files with compiled outputs and almost never matched was replaced by one dependency cache plus one cache per compiled component, shared by `appx-verify`, `diagnostic-appx`, `nightly` and `stable` through `.github/actions/restore-build-outputs`. Narrow keys and `restore-keys` mean an unrelated change still restores everything else. Nothing is trusted blindly: the stamps inside each restored directory decide whether the artefact is reused. The signing PFX is still never cached. See [docs/CACHING.md](docs/CACHING.md).

## 2026-11-01

### Fixed

**The mouse cursor should now line up at 1440p and 4K.** After the 1440p and 4K fix, the cursor could be drawn in one place while clicks landed near the top left of the screen. This also happened after switching fullscreen. The game and the cursor were using different screen sizes, and they now match. Tell us if it still happens, and include the line starting `Window size` from the shim log.

**1.12.2 no longer tries to download Linux libraries.** Preparing Minecraft 1.12.2 with Forge could stop on "Download failed after retries" at a Linux-only netty file the console never uses. Those files are no longer in the download list. If you still get a download error on 1.12.2, send the `mc_launch.log` from the launcher's log folder.

## 2026-10-31

### Added

**Minecraft 1.12.2 with Forge.** 1.12.2 is in the version list as an experimental target. It runs through Cleanroom, a version of Forge 1.12.2 that works on newer Java, so most Forge 1.12.2 mods load as they are. The controller has the same features as on newer versions: button guides, menu snapping, the radial menu, the controller settings on Back, and the console keyboard for chat and signs.

**Recommended mods for 1.12.2.** The Recommended tab now lists mods that were tested on Xbox with 1.12.2: Nothirium for faster chunk rendering, VintageFix, Universal Tweaks, Entity Culling, Had Enough Items, Xaero's Minimap and LemonSkin. OptiFine does not work on 1.12.2 in the launcher yet. It shows up in the mod list but does not change anything.

### Fixed

**The game fills the screen at 1440p and 4K.** The console used to report the same scale whatever the TV was set to, so a 1440p or 4K output showed a 1080p picture in one corner unless the scale was set by hand in `mesa_env.txt`. The launcher now reads the TV's output mode and sizes the game to match. A value set in `mesa_env.txt` still takes priority.

## 2026-10-30

### Fixed

**The controller cursor no longer hides behind modded menus.** Mods such as Essential draw their windows and popups after the game draws the menu, and the cursor used to be drawn before them, so it disappeared underneath. It is now drawn last, above the menu, any mod overlays and toasts. This applies to Fabric, Forge and NeoForge on every supported version.

## 2026-10-29

### Added

**Walking is analogue on Forge and NeoForge.** Push the left stick a little to walk slowly and all the way to run, the same as on Fabric.

**Keyboard Like Movement.** A new option in the controller settings makes the stick walk at full speed in set directions, like the keyboard. It is meant for servers that reject analogue movement, and it is available on Fabric, Forge and NeoForge for every Minecraft version.

**Show Button Guides.** A new option in the controller settings hides the button hints in menus and on the HUD.

**Latin American Spanish is included.** Choose Español (Latinoamérica) under Language in Settings. Thanks to Sumer Double P for the translation.

## 2026-10-25

### Added

**Latin American Spanish is picked automatically.** A Spanish console set to Mexico, Argentina, Colombia or another Latin American country uses a language file named `es-419` if there is one, and plain `es` otherwise.

**Translation files are checked when they are sent in.** A file that is not valid, has no name, or changes a `{0}` is flagged on the pull request. The same check runs locally with `scripts/update-translations.ps1 -Check`.

## 2026-10-24

### Added

**The launcher can be translated.** Settings has a new Language option, and each language is a plain text file in the `lang` folder. Anything a file does not translate stays in English. Every screen and message is covered, from sign in errors to pack imports, and the Remote Files page follows the chosen language too. The first time it runs, the launcher picks a language that matches the console's setting if one is available. No translations ship yet. See `docs/TRANSLATING.md` for how to add one, including how to try a file from Remote Files, which has a new Languages folder.

## 2026-10-23

### Added

**The launcher tells you when a new version is out.** When it opens, it checks GitHub for the newest version on the channel you installed. If there is a newer one, a notice shows what changed and a QR code for the release page. You can skip that version, or be reminded next time. Updating is still done from a PC, so nothing installs by itself. The check can be turned off in Settings.

**A What's new page on the main menu.** It shows the changelog without leaving the launcher. It reads the latest copy from GitHub, and falls back to the one that came with your version when you are offline.

## 2026-09-04

### Security

**The remote file server printed its access PIN into the log.** The file browser generates a six digit PIN per session, and that PIN was being written to the launch log, which is collected into crash zips. Anyone holding a crash zip who could also reach the console on the network while that same session was still running could have used it. The PIN is no longer logged, there is now a retry limit and a lockout, and it no longer falls back to a predictable value when the system random source is unavailable. The PIN is generated fresh each session, so there is nothing to change.

**Downloaded files were not always verified.** When a hash lookup failed, the error was swallowed and a blank hash was written into the download manifest, and a blank hash matched anything. Hash failures now stop the build instead.

**JAR signature checking was switched off in every shipped build.** A development setting disabling all signature algorithms had been left in the packaged Java configuration. Signature verification is back on.

**Authentication responses were parsed by scanning for text rather than by reading JSON.** The old scanner had no understanding of nesting or scope, and the entitlement check was a plain substring search. Both now parse properly.

**Raw server responses no longer end up in error messages.** Authentication failures were concatenating whole HTTP bodies into text that reached the log and then the crash zip, which could carry session material.

**The signing certificate password is no longer stored in plaintext**, and the build no longer picks an arbitrary code signing certificate from your store when the expected one is missing.

### Fixed

**1.21.4 could not launch at all.** It failed on startup with a duplicate ASM error, before a single mod loaded. Minecraft declares its own copy of ASM on 1.21.2 through 1.21.10, Fabric Loader declares a different one, and the launcher put both on the classpath. 1.21.4 was the only version in that range the launcher offered, so it was the only one anyone could run into. It now starts. The fix covers the whole range, for whenever the other versions are added.

**The version catalogue no longer lists targets with no controller support.** Sixteen entries were removed. They downloaded their full runtime during a build and had no controller variant behind them. Each will return as it gains real support.

**1.21.4 dropped to the idle framerate while playing with a controller.** Minecraft 1.21.2 added a framerate limiter that watches for keyboard and mouse activity. Controller input never reached it, so the game throttled itself mid-play. Already fixed on 1.21.11, now fixed on 1.21.4.

**The mod browser's target list ran off the bottom of the screen** once the catalogue grew past a handful of versions.

**Version numbers sorted incorrectly.** A prerelease such as `1.0-alpha` ranked above `1.0`, which could pick the wrong Forge artifact.

**A failed sign in and a first run were indistinguishable**, because a real credential store failure was being reported as an empty token.

**Bundled mods could be skipped** for a non default target when no version specific folder existed.

### Controller support on 1.20.1, 1.20.4, 1.21.1 and 1.21.4

These four shipped a reduced version of the controller mod. Everything below already worked on 1.21.11 and now works on all of them.

- **Radial menu.** Hold D-Pad Up, point with the right stick, release to run the bound action. Eight slots, each assignable to any Minecraft key binding.
- **On-screen button guide.** Context hints in menus and in the world, showing what each button does for whatever you are looking at.
- **Creative inventory.** The cursor now works on the creative screen, which it did not before.
- **Controller text entry.** The Xbox keyboard opens by itself for signs, chat, world names and server addresses, and typing updates the field as you go.
- **Full settings screen.** A Radial tab for assigning slots, and the Controls tab now runs past the controller actions into Minecraft's own key bindings, so any key can be placed on a controller input.
- **Swap Hands and the menu secondary action** were implemented but hidden. They can now be seen and rebound.
- **Analog movement.** The left stick was on or off. It is now proportional on every target.
- **Menu navigation** uses Minecraft's own navigation rather than simulated arrow keys, so focus moves correctly and no longer sticks inside a text box.
- Closing the on-screen keyboard no longer takes two button presses, and menu overlays no longer draw underneath the list behind them.

### Performance

**Logging was costing frame time.** Every log line was opening and closing its file, across four separate logger implementations. Those are now one shared logger that keeps the handle open.

**Garbage collection pauses and log churn during play have been cut**, and the watchdog no longer dumps every thread on a routine tick.

**The Mesa runtime folder was being looked up repeatedly at startup** and falling back to a legacy path each time.

### Known issue

Typing into the creative inventory search box with the controller keyboard closes the game on 1.20.1, 1.20.4 and 1.21.1. The on-screen keyboard is disabled for that one box on those three versions until the cause is found. Every other text field works, and 1.21.4 and newer are unaffected.

### Building from source

**Setup is one command.** `scripts\setup.ps1` now fetches the Mojang and Fabric metadata, client libraries, native DLLs, the Fabric installer and the asset index, then installs and patches the loader. Of the twelve prerequisites the docs used to list, only the Forge installer still has to be placed by hand, and only if you are building Forge.

**Builds are incremental.** The compatibility mod, the controller mod and the loader patches no longer wipe their output and rebuild from scratch every run. Mojang's version manifest was being fetched twenty nine times per build and is now fetched once and cached.

**Three duplicated logger classes, two duplicated settings classes and several copy pasted helpers** were replaced with shared modules.

**The GLFW shim compiles at a real warning level** rather than the lowest MSVC offers, and at the C++ standard it was written for.

**The Python asset generation step is gone.** It produced five static images from an icon that does not change, and needed a Python install with a hardcoded path.

**The controller mod build now fails if a target falls behind the newest one**, so features cannot silently go missing from a version again. An incremental build fault that skipped recompiling edited controller sources has also been fixed.

### Documentation

- `BUILDING.md` rewritten around the setup script, with the manual steps kept as an appendix for machines that cannot reach Mojang and Fabric.
- Minecraft `26.2` is now documented. It needs JDK 25, ships unobfuscated with no Fabric intermediary, and its mixins target Mojang names rather than intermediary ones.
- `THIRD-PARTY.md` added, listing every third party component with its upstream, version and licence. Vendored code now carries attribution.
- `COMPATIBLE MODS.md` renamed to `COMPATIBLE-MODS.md` so the filename has no space in it.
- Em-dashes, BOMs and trailing whitespace cleaned out, and `@author` tags corrected on three shipped mixins.

### Removed

Around 4 MB of unreferenced code and 10 MB of unused assets, including a stale patch file that no longer applied, duplicate splash screens, and several functions with no callers.
