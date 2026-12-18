# Signing and installing the APPX

An Xbox only installs a package that Device Portal can verify against a
certificate the console already trusts. The package family name (`Name` +
`Publisher`) is the app's identity: it decides which app an install updates and
which LocalState folder holds the worlds and profiles.

That gives two hard rules, and both were being broken before:

1. **Every build must be signed by the same certificate.** A fresh self-signed
   certificate on each CI run means the console sees a package signed by an
   unknown key: an update fails with `0x80070005 Access denied`, and a clean
   install fails with the generic Xbox “For some reason it didn't work” dialog.
2. **`Identity/@Publisher` must equal the certificate subject exactly.**
   `CN=BanditVault` in the manifest means the signing certificate subject has to
   be `CN=BanditVault`, character for character.

## What the repository provides

| Path | What it is |
| --- | --- |
| `signing/BanditVault-DevMode.pfx` | The one code-signing certificate every build uses (password `banditvault-devmode`). |
| `signing/BanditVault-DevMode.cer` | The public half. Import this once on the console. |
| `signing/EdgeSpoof-DevMode.pfx` | Only for the optional `-EdgeIdentity` package (password `banditvault-edgespoof`). Its subject is the Microsoft publisher string, because that identity is what the mouse experiment needs. It is a throwaway key, not a Microsoft one. |
| `signing/EdgeSpoof-DevMode.cer` | The public half of that certificate. It is a different key: import it too if you install the Edge-identity package. |
| `scripts/appx-signing.ps1` | Resolves, validates and exports the signing identity. |
| `scripts/validate-appx-package.ps1` | Unpacks a built package and checks identity, version, architecture, assets and signature. |

The PFX is a **dev-mode self-signed certificate**. It carries no Store trust and
is only useful for sideloading your own console. It is committed on purpose: a
key that lives in CI cache can be evicted, and an evicted key silently produces
uninstallable packages. Anyone with repository access can sign a package
claiming the same publisher, which is acceptable for a personal sideload build
and is exactly why the workflows prefer your own PFX when you provide one.

## Use your own PFX instead (recommended for forks)

1. Create a code-signing certificate whose `CN` matches the manifest `Publisher`:

   ```powershell
   $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject "CN=BanditVault" `
       -KeyUsage DigitalSignature -KeyExportPolicy Exportable -NotAfter (Get-Date).AddYears(10) `
       -TextExtension @("2.5.29.37={text}1.3.6.1.5.5.7.3.3","2.5.29.19={text}")
   Export-PfxCertificate -Cert $cert -FilePath .\BanditVault-DevMode.pfx `
       -Password (ConvertTo-SecureString "your-password" -AsPlainText -Force)
   Export-Certificate -Cert $cert -FilePath .\BanditVault-DevMode.cer
   ```

2. Add two repository secrets:

   ```powershell
   $b64 = [Convert]::ToBase64String([IO.File]::ReadAllBytes(".\BanditVault-DevMode.pfx"))
   $b64 | gh secret set APPX_CERT_PFX_BASE64 --repo <owner>/<repo>
   gh secret set APPX_CERT_PASSWORD --repo <owner>/<repo>   # paste the password
   ```

3. Keep the console trust in sync. If the console already trusted an older key,
   import the new `.cer` first, then deploy the new package.

The workflows use the secret when `APPX_CERT_PFX_BASE64` is set and fall back to
`signing/BanditVault-DevMode.pfx` when it is not. They never generate a
certificate. A local `build.ps1` only generates one when nothing is committed and
it is not running in CI, and it says so loudly.

## Install on the console

1. Console in Developer Mode, Device Portal open at `https://<console-ip>:11443`.
2. **Apps → Install certificate** → `BanditVault-DevMode.cer` → install into
   **Trusted People**.
3. **Apps → Install app package** → `BanditLauncher-*.appx`, plus the dependency
   packages the manifest asks for (`Microsoft.VCLibs.140.00` for this package).
4. Dev Home → the app → **App type: Game** (the launcher needs the game memory
   budget; the console resets this after every reinstall).

Installing a higher `Version` over the installed app updates it in place and
keeps LocalState. Lowering the version is refused by Device Portal, so a
diagnostic build always uses a revision at or above the nightly build you have.

## Rotating the certificate

Rotation is a deliberate, two-step operation because it changes the publisher on
the console:

1. Build and install the new package with the new certificate imported on the
   console first. It installs as a *separate* app: the package family name does
   not change if the subject stays the same, but the signing key does, so the
   console needs the new `.cer` before it accepts the package.
2. Copy worlds and profiles out of the old app with **Remote Files** if the old
   package is still installed and you want its data.

Never rotate silently inside CI. `resolve` in `scripts/appx-signing.ps1` throws
instead of generating a certificate when `GITHUB_ACTIONS` or `CI` is set.

## Checking a build before you deploy it

```powershell
.\scripts\validate-appx-package.ps1 `
    -AppxPath output\BanditLauncher_1.0.25.42.appx `
    -CerPath output\BanditVault-DevMode.cer `
    -ExpectedName BanditVault.Launcher `
    -ExpectedPublisher CN=BanditVault `
    -ExpectedVersion 1.0.25.42 `
    -ExpectedArchitecture x64
```

The Edge-identity package is a second artifact and is validated the same way:

```powershell
.\scripts\validate-appx-package.ps1 `
    -AppxPath output\BanditLauncher-EdgeSpoof_1.0.25.12.appx `
    -CerPath output\EdgeSpoof-DevMode.cer `
    -SigningPfxPath signing\EdgeSpoof-DevMode.pfx `
    -SigningPfxPassword banditvault-edgespoof `
    -ExpectedName Microsoft.MicrosoftEdge `
    -ExpectedPublisher "CN=Microsoft Corporation, O=Microsoft Corporation, L=Redmond, S=Washington, C=US" `
    -ExpectedArchitecture x64
```

See [XBOX-MOUSE.md](XBOX-MOUSE.md) for what that identity is for and what it
costs (a different package family name, so a different app with its own data).

The script prints the package family name, so the same console identity can be
confirmed between two builds. Every workflow runs it before uploading, and a
failure stops the upload.
