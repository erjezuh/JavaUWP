# Build caching

The goal is that a rebuild after a small change costs a fraction of a first
build, without ever letting an old binary reach a package. There are two layers,
and only the second one decides whether an artefact is reused.

## Layer 1: what is cached, and what invalidates it

| Cache | Path | Key inputs | Typical size |
| --- | --- | --- | --- |
| dependencies | `staging/cache` | `config/**`, `scripts/config.ps1`, `scripts/common.ps1`, `scripts/setup.ps1`, the download/prepare scripts, `patch/**` | ~3 GB |
| launcher | `staging/build/MC.Xbox` | `MC.Xbox/**`, `mouse_support/**`, `scripts/common.ps1`, `scripts/config.ps1`, `config/versions.tsv` | ~0.5 GB |
| GLFW shim | `staging/build/glfw_shim` | `glfw_shim/**`, `mouse_support/mouse_support_api.h` | small |
| mouse support | `staging/build/mouse_support` | `mouse_support/**` | small |
| Java patches | `staging/build/*.jar`, `staging/build/*_patch_*`, `staging/build/securejarhandler_uwp_patch`, `staging/build/patch-tinyremapper` | `patch/**`, `xbox_security.properties`, `build.ps1` | small |
| compat mod | `staging/build/compat_mod` | `compat_mod/**`, `config/versions.tsv` | small |

Every cache uses a primary key plus `restore-keys` with the same prefix, so a
miss on the exact key still restores the newest compatible archive instead of
starting from nothing.

The keys are deliberately narrower than the old single `hashFiles(...)` over
every source directory. Editing `scripts/validate-appx-package.ps1`, a document
or the packaging half of `build.ps1` no longer invalidates the dependency cache
or the native build.

The compiled-output caches live in one composite action,
`.github/actions/restore-build-outputs`, so all four workflows
(`appx-verify`, `diagnostic-appx`, `nightly`, `stable`) use the same layout.
Bump `CACHE_VERSION` in a workflow to retire the compiled-output caches without
touching the dependency cache.

## Layer 2: why a cache can never serve an outdated binary

`build.ps1` writes a stamp next to every artefact: a SHA-256 over the sources
that went into it, plus the compiler, SDK, JDK and flags. Before using a restored
artefact it recomputes the stamp and compares. A cache that hands back an
artefact built from older sources fails that comparison and is rebuilt; the cache
only saves the work when it really is the same work.

Two consequences worth knowing:

- An approximate cache key is safe. `restore-keys` can hand back the previous
  archive even after `build.ps1` changed, because the stamp inside it decides.
- Deleting `staging/build` by hand, or running `scripts/clean.ps1 -Apply`, only
  costs time, never correctness.

`MC.Xbox.exe` is compiled by `MC.Xbox/build_mcxbox.ps1` and the Java patches are
stamped with the hash of the function that builds them
(`Get-FunctionBuildFingerprint`), so unrelated edits to `build.ps1` do not
invalidate them.

`BANDIT_FORCE_REBUILD=1` ignores every stamp and is the escape hatch when the
toolchain changed in a way the stamp cannot see.

## What is never cached

- The signing PFX. It is decoded from the `APPX_CERT_PFX_BASE64` secret into
  `RUNNER_TEMP` for the duration of the job and is never inside a cached path.
  The password lives in `APPX_CERT_PASSWORD`. See [SIGNING.md](SIGNING.md).
- Private keys of any kind. `staging/certs` is not cached either.
- The package itself. `output/` and `staging/package` are rebuilt every run, so a
  renamed or removed file cannot linger in the next package.

## Measuring

Every `build.ps1` run prints a table like

```
=== Build timings (seconds) ===
Phase            Seconds
-----            -------
preflight            0.4
compile-native      11.2
stage-package        3.1
stage-runtime       26.4
stage-jre           58.9
stage-assets         1.8
pack-appx           34.7
```

and appends the same table to the GitHub Actions step summary, where it survives
next to the cache restore timings. `staging/notes/build-timings.txt` keeps the
raw numbers for local runs.

To compare a cache change with the previous behaviour, look at three numbers per
run: the `Restore ...` cache steps, `Build APPX`, and the total job duration.

## History

| Date | Change | Effect |
| --- | --- | --- |
| 2026-12-18 | Replaced the single 4.2 GB `staging/cache`+`staging/build` cache with a dependency cache plus five per-component build caches | an unrelated edit no longer restores and discards 4.2 GB; the JRE copy and the native build are skipped when their inputs did not change |
| 2026-12-18 | `MC.Xbox.exe` moved to `MC.Xbox/build_mcxbox.ps1`; Java patch stamps hash the builder function instead of all of `build.ps1` | packaging-only edits no longer trigger a native rebuild |
| 2026-12-18 | JRE staging uses `robocopy /MT:8 /PURGE` and a signature stamp | the three packaged runtimes are copied in parallel, `jmods` is never copied, and an unchanged runtime is skipped |
