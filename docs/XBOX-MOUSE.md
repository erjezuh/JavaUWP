# Hardware mouse on Xbox (Edge identity experiment)

The launcher can be built with the package identity of Microsoft Edge. This is
the only known way to ask the Xbox shell for a real hardware pointer, and it is
an experiment: it ships as a **second, separate package** next to the normal one.

Build it with:

```powershell
.\build.ps1 -EdgeIdentity
```

That produces `output\BanditLauncher-EdgeSpoof_<version>.appx` signed by
`signing\EdgeSpoof-DevMode.pfx`, with `output\EdgeSpoof-DevMode.cer` next to it.
The CI verification workflow builds both packages, validates both identities, and
publishes **only** `BanditLauncher-EdgeSpoof_<version>.appx`: this is the package
that runs on the console, so the artifact is a single file with nothing else in it.

## Why the identity matters

Two independent gates decide whether a physical mouse reaches a UWP app on Xbox.

1. **Input plumbing inside the app** (ours). The launcher already reads GameInput
   mouse devices, `CoreWindow` pointer events and the Win32 `GetCursorPos` /
   `GetAsyncKeyState` fallback, and forwards them to the launcher UI and to the
   GLFW shim through `mouse_support.dll`. If the shell delivers pointer input,
   the app consumes it.
2. **The per-title allowlist** (Microsoft's). Microsoft's own answer is that
   hardware mouse for UWP is opt-in per publisher and "not broadly available":
   *"For UWPs, developers are not able to enable hardware mouse support
   themselves."* There is no local switch, no capability and no manifest element
   that turns it on.

The experiment in gate 2 is to install the app under the identity of a package
that Microsoft does allow: Microsoft Edge.

Both family names are asserted by `scripts/validate-appx-package.ps1` in CI
(`-ExpectedPackageFamilyName`), so the identity cannot drift without the build
failing.

## What the spoof is and is not

- The identifier behind the allowlist is assumed to be the **package family
  name**: `<Identity Name>_<PublisherId>`. The Microsoft Edge package is
  `Microsoft.MicrosoftEdge_8wekyb3d8bbwe`.
- `PublisherId` is a Crockford base32 hash of the `Publisher` string, so
  reproducing `8wekyb3d8bbwe` requires publishing as
  `CN=Microsoft Corporation, O=Microsoft Corporation, L=Redmond, S=Washington, C=US`
  and signing with a certificate whose subject is that exact string. Both are
  what `-EdgeIdentity` does.
- It cannot reproduce Microsoft's *signature*. A dev-mode console installs a
  package signed by any trusted self-signed certificate, so this installs; a
  console build that ever validates the signer chain instead of the family name
  would reject it.
- **Nobody has published a document that says the allowlist is keyed on the
  family name.** The documented mechanism is a publisher opt-in held on the
  service side. Treat this as a hypothesis to test on your own console, not as a
  supported feature. Field reports (for example the Tiramisu project's
  `XBOX-MOUSE.md`) say a physical mouse did arrive for an Edge-identity package;
  that is the only evidence there is.

## What it costs

The package family name decides `%LOCALAPPDATA%\Packages\<PFN>`, so this is a
**different app**, not an update:

| | Normal build | Edge identity build |
| --- | --- | --- |
| Identity Name | `BanditVault.Launcher` | `Microsoft.MicrosoftEdge` |
| PFN | `BanditVault.Launcher_r9d4qta1rpjdr` | `Microsoft.MicrosoftEdge_8wekyb3d8bbwe` |
| Certificate | `signing\BanditVault-DevMode.pfx` | `signing\EdgeSpoof-DevMode.pfx` |
| Downloads, worlds, mods, accounts | its own LocalState | starts empty |

The two installs coexist. Nothing the Edge-identity package does can touch the
LocalState of the normal one, and vice versa. The `.cer` for each package has to
be trusted on the console (import it into **Trusted People**); they are different
certificates with different keys.

The Edge identity is also a name Microsoft owns: it cannot be submitted to the
Store, it may collide with the real Edge package on the console, and a future
console build may refuse it. Keep it to your own development console.

## Moving an existing install's data

The console exposes each package's local data over SMB while Dev Mode is on, and
through Device Portal's file explorer:

1. Copy `\\<console>\LocalAppData\BanditVault.Launcher_r9d4qta1rpjdr\LocalState`
   (or the same folder through Device Portal) somewhere safe.
2. Install and launch the Edge-identity package once, so its folder exists.
3. Copy the contents of the saved `LocalState` into
   `\\<console>\LocalAppData\Microsoft.MicrosoftEdge_8wekyb3d8bbwe\LocalState`.
4. Launch again. Downloads that are already present are reused; anything missing
   is verified and fetched into the new folder.

Do the copy while the app is closed. Removing a package deletes its LocalState,
so keep the backup until the new install works.

## Installing it

1. Import `EdgeSpoof-DevMode.cer` on the console (Device Portal, or copy it to
   the console and open it) into **Trusted People**.
2. Deploy the `.appx` through Device Portal as usual.
3. Launch it from the app list. It shows up as a second entry; the publisher is
   listed as `Microsoft Corporation` because the manifest says so.

If the deployment refuses:

| Error | Meaning |
| --- | --- |
| `0x80073CF3` | a package with this family name is already registered (for example a real Edge build). Uninstall it or use the normal package. |
| `0x8007000B` | the certificate subject does not match `Identity/@Publisher`. Re-import `EdgeSpoof-DevMode.cer` and use the matching `.appx`. |
| `0x800B0109` | the `.cer` is not trusted on the console yet. |

**Put the app type back to Game after installing** (Xbox settings → the app →
type), or the console keeps it in the limited app memory tier.

## Checking whether it worked

If the shell accepts the identity, a physical mouse moves the launcher cursor
without the relay, and Minecraft sees relative motion through the shim. If it
does not, nothing about the app changed: the normal build still gives you
controller navigation, the pad-as-mouse relay and keyboard input.

The honest fallback is the one already in the launcher: the relay, the pad as
mouse, and the keyboard. See [ARCHITECTURE.md](ARCHITECTURE.md) and the mouse
section of [BUILDING.md](BUILDING.md).

## The console arrow and the launcher cursor

There are two pointers on screen on a console: the one the app draws and the one
the shell draws on top of it. The launcher draws its own (it is the only way to
have a pointer that lines up with the UI scaling), so the shell arrow is switched
off with `ICoreWindow::put_PointerCursor(nullptr)`:

- `App::SetWindow`, every `Activated`, and every `VisibilityChanged` to visible
  apply it while the launcher owns the screen, because the shell restores its own
  arrow after focus changes. That is the stray white pointer that used to appear
  next to the launcher cursor.
- The GLFW shim re-applies it on every `glfwSwapBuffers`, plus on every
  `glfwSetInputMode(GLFW_CURSOR, ...)`. While the game holds the cursor
  (`GLFW_CURSOR_DISABLED`) nothing is drawn at all; in a menu the shim draws its
  own pointer, so the shell one stays off as well.
- The one exception is the on-screen keyboard. It is a system overlay the
  launcher cannot draw into, so while it is up the arrow is restored and the
  mouse stays visible over it.

## The wheel

Wheel values reach the app in two different units: physical devices and
Win32/WinRT pointer messages report a detent as `WHEEL_DELTA` (`120`), while some
relay paths already send a count of detents. `MouseMailbox::NormaliseWheel` scales
anything at or above `40` down to detents, so `MouseSupportFrame::wheel` is always
"one detent == 1.0" no matter which path fed it — that includes the in-game scroll
callback. The menus then take at most two notches per frame
(`LauncherMouse::TakeWheelNotches`) and carry the rest, instead of applying every
accumulated notch in one frame.
