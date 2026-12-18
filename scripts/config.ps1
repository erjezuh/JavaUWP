# Shared project settings. Keep version-sensitive values here so build and
# setup scripts do not drift apart.
#
# Version-bound values (MinecraftVersion, MinecraftAssetIndex,
# FabricLoaderVersion) can be overridden via environment variables so that
# build.ps1 can target a different MC version without anyone editing this file.
# The env var names match the config keys, uppercased and snake_cased:
#   MC_VERSION              -> MinecraftVersion
#   MC_ASSET_INDEX          -> MinecraftAssetIndex
#   FABRIC_LOADER_VERSION   -> FabricLoaderVersion
$ProjectConfig = [ordered]@{
    DefaultMinecraftVersion  = if ($env:DEFAULT_MC_VERSION)    { $env:DEFAULT_MC_VERSION }    else { "1.21.11" }
    VersionCatalog           = if ($env:VERSION_CATALOG)       { $env:VERSION_CATALOG }       else { "config/versions.tsv" }
    MinecraftVersion         = if ($env:MC_VERSION)            { $env:MC_VERSION }            else { "1.21.11" }
    MinecraftAssetIndex      = if ($env:MC_ASSET_INDEX)        { $env:MC_ASSET_INDEX }        else { "29" }
    FabricLoaderVersion      = if ($env:FABRIC_LOADER_VERSION) { $env:FABRIC_LOADER_VERSION } else { "0.19.5" }
    MixinVersion             = "0.17.4+mixin.0.8.7"
    JnaVersion               = "5.17.0"
    JavaRelease              = 21
    CompatModId              = "banditvault-xbox-compat"
    CompatModVersion         = "1.0.0"
    StagingDir               = "staging"
    CacheDir                 = "staging/cache"
    BuildDir                 = "staging/build"
    OutputDir                = "output"
    GameDir                  = "staging/cache/gameDir"
    AssetsDir                = "staging/cache/assets"
    NativesDir               = "staging/cache/natives-" + $(if ($env:MC_VERSION) { $env:MC_VERSION } else { "1.21.11" })
    MesaRuntimeDir           = "mesa-runtime"
    ToolsDir                 = "staging/cache/tools"
    NotesDir                 = "staging/notes"
    MetadataCacheDir         = "staging/cache/metadata"
    PackageContentDir        = "staging/package"
    CertificateDir           = "staging/certs"
    CertificateFileName      = "MC_DevMode.pfx"
    # throwaway password for a local dev-mode self-signed cert, the pfx itself is gitignored
    CertificatePassword      = if ($env:APPX_CERT_PASSWORD) { $env:APPX_CERT_PASSWORD } else { "devmode" }
    # The one certificate every build is signed with. It ships with the repository
    # because a certificate that changes between builds cannot be trusted by an
    # Xbox that already installed (or is about to install) a previous package.
    # Override it per build with APPX_CERT_PFX_PATH + APPX_CERT_PASSWORD (CI uses
    # the APPX_CERT_PFX_BASE64 / APPX_CERT_PASSWORD secrets).
    DevCertificateFileName   = "signing/BanditVault-DevMode.pfx"
    DevCertificatePassword   = "banditvault-devmode"
    DefaultCertificateSubject = "CN=BanditVault"
    # Optional identity for the Xbox hardware-mouse experiment (docs/XBOX-MOUSE.md).
    # The shell appears to gate a physical pointer per package identity, and
    # Microsoft Edge is the package it lets through. Build with -EdgeIdentity to
    # produce a second, separate package that claims that identity. It installs as
    # a different app (PFN Microsoft.MicrosoftEdge_8wekyb3d8bbwe), so it never
    # updates the BanditVault.Launcher install and never shares its LocalState.
    EdgeSpoofIdentityName      = "Microsoft.MicrosoftEdge"
    # The Publisher has to equal the signing certificate subject character by
    # character, and this string decides the publisher hash inside the PFN.
    EdgeSpoofPublisher         = "CN=Microsoft Corporation, O=Microsoft Corporation, L=Redmond, S=Washington, C=US"
    EdgeSpoofPublisherDisplayName = "Microsoft Corporation"
    EdgeSpoofCertificateFile   = "signing/EdgeSpoof-DevMode.pfx"
    EdgeSpoofCertificatePassword = "banditvault-edgespoof"
    EdgeSpoofCerFileName       = "EdgeSpoof-DevMode.cer"
}
