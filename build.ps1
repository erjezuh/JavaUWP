# Diagnostic APPX workflow trigger: version 1.0.0.4
# build.ps1 - Build and package MC Java UWP
param(
    [string]$MesaRuntimeDir = $env:MESA_UWP_DIR,
    [string]$McVersion,
    [string]$FabricLoader,
    [string]$AssetIndex,
    [string]$AppxVersion = $env:APPX_VERSION,
    [string]$SigningPfxPath = $env:APPX_CERT_PFX_PATH,
    [string]$SigningPfxPassword = $env:APPX_CERT_PASSWORD,
    [ValidateSet("", "nightly", "stable", "nightly-native")]
    [string]$ReleaseChannel = "",
    [switch]$KeepStaging,
    [switch]$SkipStopAppProcesses,
    [switch]$StopFileLockers,
    [switch]$SkipVersionManifests,
    [switch]$SkipVersionCompat,
    [switch]$IncludePrebuiltNeoForgeArtifacts,
    [switch]$StrictTargets,
    # Splits the pipeline so CI can cache and re-run the stages separately:
    #   compile - stop after the compiled outputs and Java patches exist
    #   package - reuse compiled outputs from a restored build directory
    [ValidateSet("", "all", "compile", "package")]
    [string]$Phase = "",
    # Microsoft-Edge identity experiment for hardware mouse input on Xbox, see
    # docs/XBOX-MOUSE.md. Produces a second, separate package; it never replaces
    # or updates the BanditVault.Launcher install.
    [switch]$EdgeIdentity
)

$ErrorActionPreference = "Stop"

$buildLockDirectory = Join-Path $PSScriptRoot ".local"
New-Item -ItemType Directory -Path $buildLockDirectory -Force | Out-Null
try {
    $buildLock = [System.IO.File]::Open(
        (Join-Path $buildLockDirectory "build.lock"),
        [System.IO.FileMode]::OpenOrCreate,
        [System.IO.FileAccess]::ReadWrite,
        [System.IO.FileShare]::None)
} catch [System.IO.IOException] {
    throw "Another Bandit Launcher build is already using this checkout."
}

try {

$script:BuildFailures = @()
function Add-BuildFailure {
    param(
        [Parameter(Mandatory = $true)][string]$Stage,
        [Parameter(Mandatory = $true)][string]$Target,
        [Parameter(Mandatory = $true)][string]$Reason
    )
    $script:BuildFailures += [pscustomobject]@{ Stage = $Stage; Target = $Target; Reason = $Reason }
    Write-Warning "${Stage} skipped for ${Target}: $Reason"
}

# Wall clock per build stage. The numbers are printed at the end and appended to
# the GitHub step summary, so a cache change can be judged on measurements
# instead of guesswork.
$script:BuildTimings = New-Object System.Collections.Generic.List[object]
$script:PhaseClock = [System.Diagnostics.Stopwatch]::StartNew()
$script:CurrentPhase = ""
function Enter-BuildPhase {
    param([Parameter(Mandatory = $true)][string]$Name)

    if ($script:CurrentPhase) {
        $script:BuildTimings.Add([pscustomobject]@{ Phase = $script:CurrentPhase; Seconds = [Math]::Round($script:PhaseClock.Elapsed.TotalSeconds, 1) })
        $script:PhaseClock.Restart()
    }
    $script:CurrentPhase = $Name
    Write-Host "--- phase: $Name"
    # Survives the process, so a failed CI run can report where it stopped even
    # when its log is not downloadable.
    try {
        $notes = Join-Path $PSScriptRoot "staging\notes"
        New-Item -ItemType Directory -Force -Path $notes | Out-Null
        Set-Content -LiteralPath (Join-Path $notes "current-phase.txt") -Value $Name -Encoding ascii
    } catch {
        Write-Verbose "Could not record the build phase: $($_.Exception.Message)"
    }
}
function Write-BuildTimingSummary {
    if (-not $script:CurrentPhase) { return }
    $script:BuildTimings.Add([pscustomobject]@{ Phase = $script:CurrentPhase; Seconds = [Math]::Round($script:PhaseClock.Elapsed.TotalSeconds, 1) })
    $script:CurrentPhase = ""
    $script:PhaseClock.Stop()

    $total = [Math]::Round((($script:BuildTimings | Measure-Object -Property Seconds -Sum).Sum), 1)
    Write-Host ""
    Write-Host "=== Build timings (seconds) ==="
    $script:BuildTimings | Format-Table Phase, Seconds -AutoSize | Out-String -Width 120 | Write-Host

    $lines = New-Object System.Collections.Generic.List[string]
    $lines.Add("### Build timings")
    $lines.Add("")
    $lines.Add("| Stage | Seconds |")
    $lines.Add("| --- | --- |")
    foreach ($timing in $script:BuildTimings) {
        $lines.Add("| $($timing.Phase) | $($timing.Seconds) |")
    }
    $lines.Add("| **total** | **$total** |")
    $lines.Add("")

    if ($env:GITHUB_STEP_SUMMARY) {
        try { $lines | Out-File -FilePath $env:GITHUB_STEP_SUMMARY -Encoding utf8 -Append } catch { Write-Warning "Could not append to the step summary: $($_.Exception.Message)" }
    }
    $notesDir = Join-Path $root $ProjectConfig.NotesDir
    try {
        New-Item -ItemType Directory -Force -Path $notesDir | Out-Null
        [System.IO.File]::WriteAllLines((Join-Path $notesDir "build-timings.txt"), ($script:BuildTimings | ForEach-Object { "$($_.Phase)	$($_.Seconds)" }))
    } catch {
        Write-Warning "Could not write build timings: $($_.Exception.Message)"
    }
}
Enter-BuildPhase "preflight"

# capture inherited overrides before applying command line values
$inheritedMcVersion     = $env:MC_VERSION
$inheritedFabricLoader  = $env:FABRIC_LOADER_VERSION
$inheritedAssetIndex    = $env:MC_ASSET_INDEX

# Push command-line overrides into the environment before sourcing config.
# scripts/config.ps1 honors these so every downstream script (compat mod,
# patch-fabric, etc.) sees the same chosen version.
if ($McVersion)    { $env:MC_VERSION = $McVersion }
if ($FabricLoader) { $env:FABRIC_LOADER_VERSION = $FabricLoader }
if ($AssetIndex)   { $env:MC_ASSET_INDEX = $AssetIndex }

. (Join-Path $PSScriptRoot "scripts\common.ps1")

Write-Host "=== Build preflight ==="

$root = Resolve-RepoRoot
$pkg = Get-ConfigPath "PackageContentDir"
$buildDir = Get-ConfigPath "BuildDir"
$outDir = Get-ConfigPath "OutputDir"
$gameDir = Get-ConfigPath "GameDir"
$nativesSourceDir = Get-ConfigPath "NativesDir"
$certDir = Get-ConfigPath "CertificateDir"
$mcBuildDir = Join-Path $buildDir "MC.Xbox"
$glfwBuildDir = Join-Path $buildDir "glfw_shim"
$mouseSupportBuildDir = Join-Path $buildDir "mouse_support"
$mouseSupportDll = Join-Path $mouseSupportBuildDir "mouse_support.dll"
$mouseSupportLib = Join-Path $mouseSupportBuildDir "mouse_support.lib"
$mcExe = Join-Path $mcBuildDir "MC.Xbox.exe"
$shimDll = Join-Path $glfwBuildDir "glfw.dll"
if ($Phase -eq "package") {
    # A packaging-only run must not silently rebuild: it is meant to reuse the
    # outputs that -Phase compile produced (locally, or from the CI build cache).
    foreach ($requiredOutput in @($mcExe, $shimDll, $mouseSupportDll)) {
        if (-not (Test-Path -LiteralPath $requiredOutput)) {
            throw "Phase 'package' needs compiled outputs in $buildDir but $requiredOutput is missing. Run -Phase compile first, or use -Phase all."
        }
    }
    Write-Host "Phase package: reusing compiled outputs from $buildDir"
}

$currentJavaMajor = (@(Import-Csv (Join-Path $root $ProjectConfig.VersionCatalog) -Delimiter "`t" | Where-Object { $_.javaRuntime -eq "current" } | ForEach-Object { Get-MinecraftJavaMajorVersion $_.minecraftVersion }) | Measure-Object -Maximum).Maximum
$jreSrc = Resolve-JavaHome -MajorVersion ([Math]::Max([int]$currentJavaMajor, [int]$ProjectConfig.JavaRelease))
$jre21Src = Resolve-JavaHomeExact -MajorVersion 21
$jarExe = Join-Path $jreSrc "bin\jar.exe"
if (-not (Test-Path $jarExe)) { $jarExe = "jar" }
$tools = Resolve-VSTools
$sdk = Resolve-WindowsSdk
$sdkRoot = $sdk.Root
$sdkVer = $sdk.Version
# some sdk installs ship makeappx and signtool only under an older bin version
$sdkToolsFallbackVer = "10.0.26100.0"

function Assert-AppxVersion {
    param([Parameter(Mandatory = $true)][string]$Version)

    $parts = $Version -split '\.'
    if ($parts.Count -ne 4) {
        throw "APPX version must have four numeric fields: $Version"
    }
    foreach ($part in $parts) {
        $value = 0
        if (-not [int]::TryParse($part, [ref]$value) -or $value -lt 0 -or $value -gt 65535) {
            throw "APPX version field is out of range 0..65535: $Version"
        }
    }
}

$manifestSourcePath = Join-Path $root "MC.Xbox\Package.appxmanifest"
[xml]$sourceManifest = Get-Content $manifestSourcePath
$baseVersionParts = ([string]$sourceManifest.Package.Identity.Version) -split '\.'
if ($baseVersionParts.Count -ne 4) {
    throw "Package.appxmanifest Identity Version must have four numeric fields."
}
$appVersionBase = "$($baseVersionParts[0]).$($baseVersionParts[1]).$($baseVersionParts[2])"

$identityName = [string]$sourceManifest.Package.Identity.Name
$identityPublisher = [string]$sourceManifest.Package.Identity.Publisher
$signingPfxOverride = $null
$signingPfxPasswordOverride = $null
$cerFileName = "BanditVault-DevMode.cer"
$packageFilePrefix = "BanditLauncher"
if ($EdgeIdentity) {
    $identityName = [string]$ProjectConfig.EdgeSpoofIdentityName
    $identityPublisher = [string]$ProjectConfig.EdgeSpoofPublisher
    $signingPfxOverride = Join-Path $root $ProjectConfig.EdgeSpoofCertificateFile
    $signingPfxPasswordOverride = [string]$ProjectConfig.EdgeSpoofCertificatePassword
    $cerFileName = [string]$ProjectConfig.EdgeSpoofCerFileName
    $packageFilePrefix = "BanditLauncher-EdgeSpoof"
    Write-Warning ("Edge identity enabled: the package will claim {0} with Publisher '{1}'." -f $identityName, $identityPublisher)
    Write-Warning "It installs as a different app: it does not update BanditVault.Launcher and does not see its LocalState."
}

# Auto-increment local builds from the package manifest base version so installs
# update in place while CI can provide an exact APPX_VERSION for nightlies.
$verFile = Join-Path $root ".local\app_build.txt"
$verFileExisted = Test-Path $verFile
if ($AppxVersion) {
    Assert-AppxVersion $AppxVersion
    $appVersion = $AppxVersion
} else {
    $verRev = [int]$baseVersionParts[3]
    if ($verFileExisted) {
        $prevParts = ((Get-Content $verFile -Raw).Trim()) -split '\.'
        $prevBase = if ($prevParts.Count -eq 4) { "$($prevParts[0]).$($prevParts[1]).$($prevParts[2])" } else { "" }
        if ($prevBase -eq $appVersionBase) { $verRev = [int]$prevParts[3] + 1 }
    }
    if ($verRev -gt 65535) { $verRev = 65535 }
    $appVersion = "$appVersionBase.$verRev"
}
Ensure-Dir (Split-Path $verFile)
Set-Content -Path $verFile -Value $appVersion -NoNewline
$appx = Join-Path $outDir ("{0}_{1}.appx" -f $packageFilePrefix, $appVersion)

$mcVersionSource = if ($McVersion) {
    "-McVersion"
} elseif ($inheritedMcVersion) {
    "MC_VERSION inherited from this shell"
} else {
    "config.ps1 default"
}
$fabricLoaderSource = if ($FabricLoader) {
    "-FabricLoader"
} elseif ($inheritedFabricLoader) {
    "FABRIC_LOADER_VERSION inherited from this shell"
} else {
    "config.ps1 default"
}
$appVersionSource = if ($AppxVersion) {
    "-AppxVersion"
} elseif ($verFileExisted) {
    ".local\app_build.txt"
} else {
    "fresh worktree, first build off the manifest base"
}

Write-Host ""
Write-Host "Resolved build target:"
Write-Host ("  MC version      {0}  ({1})" -f $ProjectConfig.MinecraftVersion, $mcVersionSource)
Write-Host ("  Fabric loader   {0}  ({1})" -f $ProjectConfig.FabricLoaderVersion, $fabricLoaderSource)
Write-Host ("  Asset index     {0}" -f $ProjectConfig.MinecraftAssetIndex)
Write-Host ("  Appx version    {0}  ({1})" -f $appVersion, $appVersionSource)
Write-Host ""

foreach ($inherited in @(
    @{ Name = "MC_VERSION";            Value = $inheritedMcVersion;    Param = $McVersion },
    @{ Name = "FABRIC_LOADER_VERSION"; Value = $inheritedFabricLoader; Param = $FabricLoader },
    @{ Name = "MC_ASSET_INDEX";        Value = $inheritedAssetIndex;   Param = $AssetIndex })) {
    if ($inherited.Value -and -not $inherited.Param) {
        Write-Warning ("{0}={1} was already set in this shell and is retargeting this build. Clear it with `$env:{0} = `$null, or open a new terminal." -f $inherited.Name, $inherited.Value)
    }
}

if (-not $AppxVersion -and -not $verFileExisted) {
    Write-Warning "No .local\app_build.txt in this worktree, so the appx stamps $appVersion. Anything already installed on the console at a higher version will not be replaced by it."
}

function Stop-BuildBlockingProcesses {
    param(
        [Parameter(Mandatory = $true)]
        [string]$PackageName,

        [Parameter(Mandatory = $true)]
        [string]$RootPath,

        [Parameter(Mandatory = $true)]
        [string]$PackageContentPath,

        [Parameter(Mandatory = $true)]
        [string]$OutputPath,

        [string[]]$LockPaths = @()
    )

    $rootMatch = $RootPath.Replace('\', '\\')
    $pkgMatch = $PackageContentPath.Replace('\', '\\')
    $outMatch = $OutputPath.Replace('\', '\\')

    function Get-RestartManagerLockingProcessIds {
        param(
            [Parameter(Mandatory = $true)]
            [string[]]$Paths
        )

        $existingPaths = @($Paths | Where-Object { $_ -and (Test-Path -LiteralPath $_) } | ForEach-Object { (Resolve-Path -LiteralPath $_).Path })
        if (-not $existingPaths) { return @() }

        if (-not ("BuildRestartManager" -as [type])) {
            Add-Type -TypeDefinition @"
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;

public static class BuildRestartManager
{
    const int CCH_RM_SESSION_KEY = 32;
    const int ERROR_MORE_DATA = 234;

    [StructLayout(LayoutKind.Sequential)]
    struct FILETIME
    {
        public uint dwLowDateTime;
        public uint dwHighDateTime;
    }

    [StructLayout(LayoutKind.Sequential)]
    struct RM_UNIQUE_PROCESS
    {
        public int dwProcessId;
        public FILETIME ProcessStartTime;
    }

    enum RM_APP_TYPE
    {
        RmUnknownApp = 0,
        RmMainWindow = 1,
        RmOtherWindow = 2,
        RmService = 3,
        RmExplorer = 4,
        RmConsole = 5,
        RmCritical = 1000
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    struct RM_PROCESS_INFO
    {
        public RM_UNIQUE_PROCESS Process;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)]
        public string strAppName;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 64)]
        public string strServiceShortName;
        public RM_APP_TYPE ApplicationType;
        public uint AppStatus;
        public uint TSSessionId;
        [MarshalAs(UnmanagedType.Bool)]
        public bool bRestartable;
    }

    [DllImport("rstrtmgr.dll", CharSet = CharSet.Unicode)]
    static extern int RmStartSession(out uint pSessionHandle, int dwSessionFlags, StringBuilder strSessionKey);

    [DllImport("rstrtmgr.dll", CharSet = CharSet.Unicode)]
    static extern int RmRegisterResources(uint pSessionHandle, uint nFiles, string[] rgsFilenames, uint nApplications, IntPtr rgApplications, uint nServices, string[] rgsServiceNames);

    [DllImport("rstrtmgr.dll")]
    static extern int RmGetList(uint dwSessionHandle, out uint pnProcInfoNeeded, ref uint pnProcInfo, [In, Out] RM_PROCESS_INFO[] rgAffectedApps, ref uint lpdwRebootReasons);

    [DllImport("rstrtmgr.dll")]
    static extern int RmEndSession(uint pSessionHandle);

    public static int[] GetLockingProcessIds(string[] paths)
    {
        uint handle;
        var key = new StringBuilder(CCH_RM_SESSION_KEY + 1);
        int result = RmStartSession(out handle, 0, key);
        if (result != 0) return new int[0];

        try
        {
            result = RmRegisterResources(handle, (uint)paths.Length, paths, 0, IntPtr.Zero, 0, null);
            if (result != 0) return new int[0];

            uint needed;
            uint count = 0;
            uint reasons = 0;
            result = RmGetList(handle, out needed, ref count, null, ref reasons);
            if (result != ERROR_MORE_DATA || needed == 0) return new int[0];

            count = needed;
            var processes = new RM_PROCESS_INFO[count];
            result = RmGetList(handle, out needed, ref count, processes, ref reasons);
            if (result != 0) return new int[0];

            var ids = new List<int>();
            for (int i = 0; i < count; i++)
            {
                int id = processes[i].Process.dwProcessId;
                if (!ids.Contains(id)) ids.Add(id);
            }
            return ids.ToArray();
        }
        finally
        {
            RmEndSession(handle);
        }
    }
}
"@
        }

        return [BuildRestartManager]::GetLockingProcessIds($existingPaths)
    }

    $allProcesses = @(Get-CimInstance Win32_Process)
    $lockProcessIds = @()
    if ($LockPaths -and $LockPaths.Count -gt 0) {
        Write-Host "Checking file lockers..."
        $lockProcessIds = @(Get-RestartManagerLockingProcessIds -Paths $LockPaths | Where-Object { $_ -and $_ -ne $PID })
    }

    $matches = $allProcesses |
        Where-Object {
            $name = $_.Name
            $path = [string]$_.ExecutablePath
            $cmd = [string]$_.CommandLine
            $matched = $false

            if ($_.ProcessId -ne $PID) {
                if ($lockProcessIds -contains $_.ProcessId) { $matched = $true }
                if ($name -ieq "MC.Xbox.exe") { $matched = $true }
                if ($PackageName -and ($path -like "*$PackageName*" -or $cmd -like "*$PackageName*")) { $matched = $true }

                $isPackagingTool = $name -ieq "makeappx.exe" -or $name -ieq "signtool.exe"
                if ($isPackagingTool -and (
                    $cmd -like "*$RootPath*" -or
                    $cmd -like "*$rootMatch*" -or
                    $cmd -like "*$PackageContentPath*" -or
                    $cmd -like "*$pkgMatch*" -or
                    $cmd -like "*$OutputPath*" -or
                    $cmd -like "*$outMatch*")) {
                    $matched = $true
                }
            }

            $matched
        }

    if (-not $matches) {
        Write-Host "No running app/package processes found."
        return
    }

    Write-Host "Stopping running app/package processes..."
    $restartExplorer = $false
    foreach ($proc in $matches) {
        Write-Host "  Stop PID $($proc.ProcessId) $($proc.Name)"
        if ($proc.Name -ieq "explorer.exe") {
            $restartExplorer = $true
        }
        Stop-Process -Id $proc.ProcessId -Force -ErrorAction SilentlyContinue
    }

    Start-Sleep -Milliseconds 500
    if ($restartExplorer) {
        Start-Process explorer.exe
    }
}

if (-not $SkipStopAppProcesses) {
    $packageName = $identityName
    $lockPaths = if ($StopFileLockers) { @($appx) } else { @() }
    Stop-BuildBlockingProcesses `
        -PackageName $packageName `
        -RootPath $root `
        -PackageContentPath $pkg `
        -OutputPath $appx `
        -LockPaths $lockPaths
}

Ensure-Dir $buildDir, $outDir, $certDir, $mcBuildDir, $glfwBuildDir

Enter-BuildPhase "compile-native"
Write-Host "=== Building MC.Xbox.exe ==="
& (Join-Path $root "MC.Xbox\build_mcxbox.ps1") -OutputDir $mcBuildDir -JavaHome $jreSrc -ReleaseChannel $ReleaseChannel
if (-not (Test-Path $mcExe)) { throw "MC.Xbox.exe missing after build: $mcExe" }

Write-Host "=== Building mouse support DLL ==="
& (Join-Path $root "mouse_support\build_mouse_support.ps1") -OutputDir $mouseSupportBuildDir
if (-not (Test-Path $mouseSupportDll)) { throw "mouse_support DLL missing after build: $mouseSupportDll" }

Write-Host "=== Building GLFW CoreWindow shim ==="
& (Join-Path $root "glfw_shim\build_glfw.ps1") -OutputDir $glfwBuildDir -MouseSupportLib $mouseSupportLib -MouseSupportInclude (Join-Path $root "mouse_support")
if (-not (Test-Path $shimDll)) { throw "GLFW shim DLL missing after build: $shimDll" }

Write-Host "=== Building Xbox compatibility mod ==="
& (Join-Path $root "compat_mod\build_compat_mod.ps1")

# Minecraft controller mod intentionally omitted; Xbox controller navigation remains in the launcher UI.

Enter-BuildPhase "stage-package"
Write-Host "=== Assembling PackageContent ==="
Remove-Item -Recurse -Force $pkg -ErrorAction SilentlyContinue
Ensure-Dir (Join-Path $pkg "Assets")
Ensure-Dir (Join-Path $pkg "natives")
Ensure-Dir (Join-Path $pkg "graphics\mesa")
# runtime/ holds only launcher-owned or intentionally patched runtime pieces.
# Mojang/Fabric game files are downloaded into LocalState after auth.
Ensure-Dir (Join-Path $pkg "runtime")
Ensure-Dir (Join-Path $pkg "runtime\log_configs")
Ensure-Dir (Join-Path $pkg "runtime\bundled-mods")
Ensure-Dir (Join-Path $pkg "runtime\libraries")
# Build a small Java agent that records the exact temp-directory operations supported by
# the Xbox UWP filesystem. It runs before Minecraft/ForgeRust and writes to redirected stderr.
# Every .java in diagnostics\ is compiled into the one agent jar: TempAccessProbeAgent
# is the Premain-Class and StartupProfiler is the startup sampler it installs.
$diagnosticSources = @(Get-ChildItem -Path (Join-Path $root "diagnostics") -Filter *.java -File |
    Sort-Object Name | Select-Object -ExpandProperty FullName)
$diagnosticBuild = Join-Path $buildDir "diagnostics\temp-access-probe"
$diagnosticClasses = Join-Path $diagnosticBuild "classes"
$diagnosticJar = Join-Path $diagnosticBuild "temp-access-probe.jar"
$diagnosticManifest = Join-Path $diagnosticBuild "MANIFEST.MF"
$diagnosticJavac = Join-Path $jre21Src "bin\javac.exe"
$diagnosticJarTool = Join-Path $jre21Src "bin\jar.exe"
if ($diagnosticSources.Count -eq 0) { throw "Diagnostic agent sources missing in $(Join-Path $root "diagnostics")" }
if (-not (Test-Path $diagnosticJavac) -or -not (Test-Path $diagnosticJarTool)) {
    throw "JDK 21 compiler/jar tools are required for the temp access diagnostic agent."
}
Remove-Item -Recurse -Force $diagnosticBuild -ErrorAction SilentlyContinue
Ensure-Dir $diagnosticClasses
& $diagnosticJavac --release 21 -proc:none -d $diagnosticClasses @diagnosticSources
if ($LASTEXITCODE -ne 0) { throw "Temp access diagnostic agent compilation failed." }
"Premain-Class: banditvault.diagnostics.TempAccessProbeAgent`r`nCan-Redefine-Classes: false`r`n" |
    Set-Content -Path $diagnosticManifest -Encoding ascii
& $diagnosticJarTool cfm $diagnosticJar $diagnosticManifest -C $diagnosticClasses .
if ($LASTEXITCODE -ne 0 -or -not (Test-Path $diagnosticJar)) { throw "Temp access diagnostic agent packaging failed." }
$diagnosticDestination = Join-Path $pkg "runtime\diagnostics"
Ensure-Dir $diagnosticDestination
Copy-Item $diagnosticJar (Join-Path $diagnosticDestination "temp-access-probe.jar") -Force
Write-Host "Packaged Java temp access diagnostic agent."


Copy-Item $mcExe (Join-Path $pkg "MC.Xbox.exe")

$manifestOut = Join-Path $pkg "AppxManifest.xml"
$manifestText = [System.IO.File]::ReadAllText($manifestSourcePath)
$manifestText = [regex]::Replace($manifestText, '(<Identity\b[^>]*\bVersion=")\d+\.\d+\.\d+\.\d+(")', ('${1}' + $appVersion + '${2}'))
if ($EdgeIdentity) {
    # Only the staged copy changes; MC.Xbox/Package.appxmanifest keeps the real
    # identity so nothing else in the build depends on the experiment.
    $manifestText = [regex]::Replace($manifestText, '(<Identity\b[^>]*\bName=")[^"]*(")', ('${1}' + $identityName + '${2}'))
    $manifestText = [regex]::Replace($manifestText, '(<Identity\b[^>]*\bPublisher=")[^"]*(")', ('${1}' + $identityPublisher + '${2}'))
    $manifestText = [regex]::Replace($manifestText, '(<PublisherDisplayName>)[^<]*(</PublisherDisplayName>)', ('${1}' + $ProjectConfig.EdgeSpoofPublisherDisplayName + '${2}'))
}
[System.IO.File]::WriteAllText($manifestOut, $manifestText)
Write-Host "App package version: $appVersion"

Write-Host "Copying launcher-owned runtime files..."
$versionCatalogSource = Join-Path $root $ProjectConfig.VersionCatalog
if (-not (Test-Path $versionCatalogSource)) {
    throw "Version catalog not found at $versionCatalogSource"
}
Copy-Item $versionCatalogSource (Join-Path $pkg "runtime\version_catalog.tsv") -Force
Write-Host "Version catalog: $versionCatalogSource"

$recommendedModsSource = Join-Path $root "config\recommended-mods.json"
if (-not (Test-Path $recommendedModsSource)) {
    throw "Recommended mods file not found at $recommendedModsSource"
}
Copy-Item $recommendedModsSource (Join-Path $pkg "runtime\recommended-mods.json") -Force
Write-Host "Recommended mods: $recommendedModsSource"

# the launcher shows this when it cannot reach GitHub for a newer copy
$changelogSource = Join-Path $root "CHANGELOG.md"
if (-not (Test-Path $changelogSource)) {
    throw "Changelog not found at $changelogSource"
}
Copy-Item $changelogSource (Join-Path $pkg "CHANGELOG.md") -Force

$languageSource = Join-Path $root "MC.Xbox\lang"
Ensure-Dir (Join-Path $pkg "lang")
Copy-Item (Join-Path $languageSource "*.json") (Join-Path $pkg "lang") -Force

# NeoForge client jars are derived from the Minecraft client. Keep them out of normal and
# nightly builds; opt in only for private diagnostics while on-device generation is being fixed.
$prebuiltLibs = Join-Path $root "prebuilt\neoforge\libraries"
if (($IncludePrebuiltNeoForgeArtifacts -or $env:BANDIT_INCLUDE_PREBUILT_NEOFORGE_ARTIFACTS -eq "1") -and (Test-Path $prebuiltLibs)) {
    $prebuiltDst = Join-Path $pkg "runtime\libraries"
    Get-ChildItem $prebuiltLibs -Recurse -File | ForEach-Object {
        $rel = $_.FullName.Substring($prebuiltLibs.Length).TrimStart('\')
        $dst = Join-Path $prebuiltDst $rel
        Ensure-Dir (Split-Path $dst -Parent)
        Copy-Item $_.FullName $dst -Force
    }
    Write-Host "Packaged prebuilt NeoForge client jars from $prebuiltLibs"
} elseif (Test-Path $prebuiltLibs) {
    Write-Host "Skipping prebuilt NeoForge client jars. Use -IncludePrebuiltNeoForgeArtifacts for private diagnostics."
}

function Ensure-FabricLoaderJar {
    param([Parameter(Mandatory = $true)][string]$LoaderVersion)

    $loaderRelative = "net\fabricmc\fabric-loader\$LoaderVersion\fabric-loader-$LoaderVersion.jar"
    $loaderSrc = Join-Path $gameDir "libraries\$loaderRelative"
    $loaderUrl = "https://maven.fabricmc.net/net/fabricmc/fabric-loader/$LoaderVersion/fabric-loader-$LoaderVersion.jar"
    Save-RemoteFile -Uri $loaderUrl -Path $loaderSrc

    & (Join-Path $root "scripts\patch-fabric.ps1") -LoaderVersion $LoaderVersion

    $loaderDst = Join-Path $pkg "runtime\libraries\$loaderRelative"
    Ensure-Dir (Split-Path $loaderDst -Parent)
    Copy-Item $loaderSrc $loaderDst -Force
    Write-Host "Packaged patched Fabric loader $LoaderVersion"
}

function Ensure-TinyRemapperJar {
    param([Parameter(Mandatory = $true)][string]$TinyRemapperVersion)

    $tinyRelative = "net\fabricmc\tiny-remapper\$TinyRemapperVersion\tiny-remapper-$TinyRemapperVersion.jar"
    $tinySrc = Join-Path $gameDir "libraries\$tinyRelative"
    $tinyUrl = "https://maven.fabricmc.net/net/fabricmc/tiny-remapper/$TinyRemapperVersion/tiny-remapper-$TinyRemapperVersion.jar"
    Save-RemoteFile -Uri $tinyUrl -Path $tinySrc

    $java = Resolve-JavaHome
    $jarExe = Join-Path $java "bin\jar.exe"
    $tmp = Join-Path $buildDir "patch-tinyremapper\$TinyRemapperVersion"
    $srcTmp = Join-Path $tmp "src\net\fabricmc\tinyremapper"
    $classesTmp = Join-Path $tmp "classes"
    $jarTmp = Join-Path $tmp "jar"
    $patchedTiny = Join-Path $tmp "tiny-remapper-$TinyRemapperVersion-patched.jar"
    $tinyPatchSources = @("FileSystemReference.java", "FileSystemHandler.java", "OutputConsumerPath.java" | ForEach-Object { Join-Path $root "patch\$_" })
    $tinyStampPath = Join-Path $buildDir "patch-tinyremapper\$TinyRemapperVersion.stamp"
    $tinyStamp = New-BuildStamp `
        -Values @("tinyremapper_patch", $TinyRemapperVersion, $java, (Get-FunctionBuildFingerprint -FunctionName "Ensure-TinyRemapperJar" -ScriptPath $PSCommandPath)) `
        -ContentFiles (@($tinyPatchSources)) `
        -DependencyFiles @($tinySrc)

    if (-not (Test-BuildStampCurrent -StampPath $tinyStampPath -Stamp $tinyStamp -RequiredOutputs @($patchedTiny))) {
        Write-Host "Patching TinyRemapper $TinyRemapperVersion for Xbox filesystem..."
        Remove-Item -Recurse -Force $tmp -ErrorAction SilentlyContinue
        Ensure-Dir $srcTmp, $classesTmp, $jarTmp

        foreach ($name in @("FileSystemReference.java", "FileSystemHandler.java", "OutputConsumerPath.java")) {
            $sourcePath = Join-Path $root "patch\$name"
            $sourceText = [System.IO.File]::ReadAllText($sourcePath)
            $sourceText = $sourceText.Replace(
                "package net.fabricmc.loader.impl.lib.tinyremapper;",
                "package net.fabricmc.tinyremapper;")
            [System.IO.File]::WriteAllText((Join-Path $srcTmp $name), $sourceText)
        }

        & (Join-Path $java "bin\javac.exe") --release 21 -cp $tinySrc -d $classesTmp `
            (Join-Path $srcTmp "FileSystemReference.java") `
            (Join-Path $srcTmp "FileSystemHandler.java") `
            (Join-Path $srcTmp "OutputConsumerPath.java")
        if ($LASTEXITCODE -ne 0) { throw "TinyRemapper patch compile failed for $TinyRemapperVersion" }

        Push-Location $jarTmp
        & $jarExe xf $tinySrc
        Pop-Location
        if ($LASTEXITCODE -ne 0) { throw "TinyRemapper JAR extract failed for $TinyRemapperVersion" }

        $classFiles = Get-ChildItem -LiteralPath $classesTmp -Recurse -Filter "*.class"
        foreach ($classFile in $classFiles) {
            $relativePath = $classFile.FullName.Substring($classesTmp.Length).TrimStart('\', '/')
            $dst = Join-Path $jarTmp $relativePath
            Ensure-Dir (Split-Path $dst -Parent)
            Copy-Item -LiteralPath $classFile.FullName -Destination $dst -Force
            Write-Host "  injected $($relativePath.Replace('\', '/'))"
        }

        $metaInf = Join-Path $jarTmp "META-INF"
        if (Test-Path $metaInf) {
            Get-ChildItem -LiteralPath $metaInf -File |
                Where-Object { $_.Name -match '\.(SF|RSA|DSA|EC)$' } |
                ForEach-Object { Remove-Item -LiteralPath $_.FullName -Force }
        }
        $manifest = Join-Path $jarTmp "META-INF\MANIFEST.MF"
        $manifestCopy = Join-Path $tmp "MANIFEST.MF"
        if (Test-Path $manifest) {
            Copy-Item -LiteralPath $manifest -Destination $manifestCopy -Force
            Remove-Item -LiteralPath $manifest -Force
        }
        if (Test-Path $manifestCopy) {
            & $jarExe cfm $patchedTiny $manifestCopy -C $jarTmp .
        } else {
            & $jarExe cf $patchedTiny -C $jarTmp .
        }
        if ($LASTEXITCODE -ne 0) { throw "TinyRemapper JAR repack failed for $TinyRemapperVersion" }
        Set-BuildStamp -StampPath $tinyStampPath -Stamp $tinyStamp
    }

    $tinyDst = Join-Path $pkg "runtime\libraries\$tinyRelative"
    Ensure-Dir (Split-Path $tinyDst -Parent)
    Copy-Item $patchedTiny $tinyDst -Force
    Write-Host "Packaged patched TinyRemapper $TinyRemapperVersion"
}

$catalog = @(Import-Csv -Path $versionCatalogSource -Delimiter "`t")
$manifestTargets = @(
    $catalog |
        Where-Object { $_.loader -and $_.loaderVersion -and $_.loaderVersion -ne "selected" -and $_.loaderVersion -ne "none" }
)
$fabricTargets = @($manifestTargets | Where-Object { $_.loader -eq "fabric" })
$forgeTargets = @($manifestTargets | Where-Object { $_.loader -eq "forge" })
$neoForgeTargets = @($manifestTargets | Where-Object { $_.loader -eq "neoforge" })
$cleanroomTargets = @($manifestTargets | Where-Object { $_.loader -eq "cleanroom" })
function Test-ForgeControllerTarget {
    param([Parameter(Mandatory = $true)]$Target)

    return $Target.loader -eq "forge" -and $Target.controllerProvider -eq "forge"
}

function Test-FabricControllerTarget {
    param([Parameter(Mandatory = $true)]$Target)

    return $Target.loader -eq "fabric" -and $Target.controllerProvider -eq "fabric"
}

function Test-NeoForgeControllerTarget {
    param([Parameter(Mandatory = $true)]$Target)

    return $Target.loader -eq "neoforge" -and $Target.controllerProvider -eq "neoforge"
}

$fabricLoaderVersions = @($ProjectConfig.FabricLoaderVersion) + @($fabricTargets | ForEach-Object { $_.loaderVersion }) |
    Where-Object { $_ } |
    Select-Object -Unique
foreach ($loaderVersion in $fabricLoaderVersions) {
    try {
        Ensure-FabricLoaderJar -LoaderVersion $loaderVersion
    } catch {
        if ($loaderVersion -eq $ProjectConfig.FabricLoaderVersion) {
            throw
        }
        Add-BuildFailure -Stage "Patched Fabric loader" -Target $loaderVersion -Reason $_.Exception.Message
    }
}
if ($fabricLoaderVersions -contains "0.14.25") {
    Ensure-TinyRemapperJar -TinyRemapperVersion "0.8.2"
}
# Bundled mods (compat mod, optionally diagnostics) live under runtime\bundled-mods.
# App.cpp copies them into LocalState\game\mods on launch.
foreach ($name in @("banditvault-xbox-compat-1.0.0.jar")) {
    $source = Join-Path $gameDir "mods\$name"
    if (-not (Test-JarComplete $source)) { throw "Required bundled mod missing or incomplete $source" }
    Copy-Item -LiteralPath $source -Destination (Join-Path $pkg "runtime\bundled-mods\$name") -Force
}

Enter-BuildPhase "stage-runtime"
Write-Host "Copying natives..."
Copy-Item (Join-Path $nativesSourceDir "*.dll") (Join-Path $pkg "natives\")

Write-Host "Extracting JNA native..."
Add-Type -AssemblyName System.IO.Compression.FileSystem
$jnaVersion = $ProjectConfig.JnaVersion
$jnaJar = Join-Path $gameDir "libraries\net\java\dev\jna\jna\$jnaVersion\jna-$jnaVersion.jar"
if (Test-Path $jnaJar) {
    $zip = [System.IO.Compression.ZipFile]::OpenRead($jnaJar)
    try {
        $entry = $zip.Entries | Where-Object { $_.FullName -eq "com/sun/jna/win32-x86-64/jnidispatch.dll" } | Select-Object -First 1
        if ($entry) {
            [System.IO.Compression.ZipFileExtensions]::ExtractToFile($entry, (Join-Path $pkg "natives\jnidispatch.dll"), $true)
            Write-Host "JNA: jnidispatch.dll"
        } else {
            Write-Warning "win32-x86-64/jnidispatch.dll not found in $jnaJar"
        }
    } finally {
        $zip.Dispose()
    }
}

Write-Host "Copying GLFW shim..."
Copy-Item $shimDll (Join-Path $pkg "natives\glfw.dll") -Force
Copy-Item $mouseSupportDll (Join-Path $pkg "mouse_support.dll") -Force
Copy-Item $mouseSupportDll (Join-Path $pkg "natives\mouse_support.dll") -Force

Write-Host "Copying Mesa runtime..."
$mesaRuntime = Resolve-MesaRuntimeDir -MesaRuntimeDir $MesaRuntimeDir
Write-Host "Mesa runtime source: $mesaRuntime"
foreach ($dll in Get-MesaRuntimeDllNames) {
    $source = Join-Path $mesaRuntime $dll
    if (Test-Path $source) {
        Copy-Item $source (Join-Path $pkg $dll) -Force
        Copy-Item $source (Join-Path $pkg "natives\$dll") -Force
        Copy-Item $source (Join-Path $pkg "graphics\mesa\$dll") -Force
        Write-Host "Mesa: $dll"
    }
}

$manifestGenerator = Join-Path $root "scripts\new-download-manifest.ps1"
$manifestCacheRoot = Join-Path (Get-ConfigPath "StagingDir") "cache\manifests"
Ensure-Dir $manifestCacheRoot

function Copy-CachedVersionManifest {
    param(
        [Parameter(Mandatory = $true)][string]$MinecraftVersion,
        [Parameter(Mandatory = $true)][string]$Loader,
        [Parameter(Mandatory = $true)][string]$LoaderVersion,
        [Parameter(Mandatory = $true)][string]$OutputPath
    )

    $targetId = "$MinecraftVersion-$Loader-$LoaderVersion"
    $cachePath = Join-Path $manifestCacheRoot "$targetId.tsv"
    $stampPath = "$cachePath.stamp"
    $stamp = New-BuildStamp `
        -Values @("download_manifest", $MinecraftVersion, $Loader, $LoaderVersion) `
        -ContentFiles @($manifestGenerator, (Join-Path $root "scripts\common.ps1"))

    if (Test-BuildStampCurrent -StampPath $stampPath -Stamp $stamp -RequiredOutputs @($cachePath)) {
        Write-Host "Download manifest up to date: $targetId"
    } else {
        Write-Host "Generating download manifest: $targetId"
        & $manifestGenerator `
            -MinecraftVersion $MinecraftVersion `
            -Loader $Loader `
            -LoaderVersion $LoaderVersion `
            -OutputPath $cachePath
        Set-BuildStamp -StampPath $stampPath -Stamp $stamp
    }

    Ensure-Dir (Split-Path $OutputPath -Parent)
    Copy-Item -LiteralPath $cachePath -Destination $OutputPath -Force
}

$defaultDownloadManifest = Join-Path $pkg "download_manifest.tsv"
Copy-CachedVersionManifest `
    -MinecraftVersion $ProjectConfig.MinecraftVersion `
    -Loader "fabric" `
    -LoaderVersion $ProjectConfig.FabricLoaderVersion `
    -OutputPath $defaultDownloadManifest

$manifestsDir = Join-Path $pkg "runtime\manifests"
Ensure-Dir $manifestsDir
$defaultTargetId = "$($ProjectConfig.MinecraftVersion)-fabric-$($ProjectConfig.FabricLoaderVersion)"
Ensure-Dir (Join-Path $pkg "runtime\version-mods\$defaultTargetId")
foreach ($name in @("banditvault-xbox-compat-1.0.0.jar")) {
    Copy-Item (Join-Path $pkg "runtime\bundled-mods\$name") (Join-Path $pkg "runtime\version-mods\$defaultTargetId\$name") -Force
}
Copy-Item -Force $defaultDownloadManifest (Join-Path $manifestsDir "$defaultTargetId.tsv")
Write-Host "Default per-version manifest: $defaultTargetId.tsv"

if (-not $SkipVersionManifests) {
    foreach ($row in $manifestTargets) {
        $lv = $row.loaderVersion
        $loader = $row.loader.ToLowerInvariant()
        $targetId = "$($row.minecraftVersion)-$loader-$lv"
        if ($targetId -eq $defaultTargetId) { continue }
        $out = Join-Path $manifestsDir "$targetId.tsv"
        try {
            Copy-CachedVersionManifest `
                -MinecraftVersion $row.minecraftVersion `
                -Loader $loader `
                -LoaderVersion $lv `
                -OutputPath $out
        } catch {
            Add-BuildFailure -Stage "Download manifest" -Target $targetId -Reason $_.Exception.Message
            if (Test-Path $out) { Remove-Item -Force $out }
        }
    }
} else {
    Write-Host "Skipping extra per-version manifests (-SkipVersionManifests)"
}

if (-not $SkipVersionCompat) {
    $versionModsRoot = Join-Path $pkg "runtime\version-mods"
    Ensure-Dir $versionModsRoot
    foreach ($row in $fabricTargets) {
        $lv = $row.loaderVersion
        $targetId = "$($row.minecraftVersion)-fabric-$lv"
        if ($targetId -eq $defaultTargetId) { continue }
        $outDir = Join-Path $versionModsRoot $targetId
        Write-Host "Building per-version compat mod: $targetId"
        try {
            & (Join-Path $root "compat_mod\build_compat_mod.ps1") `
                -MinecraftVersion $row.minecraftVersion `
                -LoaderVersion $lv `
                -OutputDir $outDir
        } catch {
            Add-BuildFailure -Stage "Compat mod" -Target $targetId -Reason $_.Exception.Message
            if (Test-Path $outDir) { Remove-Item -Recurse -Force $outDir }
        }
    }

} else {
    Write-Host "Skipping per-version compat mods (-SkipVersionCompat)"
}

Copy-Item -Force (Join-Path $root "log_configs\client-uwp.xml") (Join-Path $pkg "runtime\log_configs\client-uwp.xml")

$screenshotSource = Join-Path $root "MC.Xbox\Assets\screenshots"
if (Test-Path $screenshotSource) {
    $screenshotTarget = Join-Path $pkg "Assets\screenshots"
    Ensure-Dir $screenshotTarget
    Copy-Item -Force (Join-Path $screenshotSource "*.png") $screenshotTarget
    Write-Host "Copied menu screenshot assets from $screenshotSource"
}

function Get-JrePackageSignature {
    param(
        [Parameter(Mandatory = $true)][string]$JavaHome,
        [Parameter(Mandatory = $true)][string]$PackageRelativeDir,
        [Parameter(Mandatory = $true)][string]$SecurityPropertiesPath
    )

    # A jre is thousands of files, so hashing it is not worth it. The jdk release
    # file identifies the runtime build, and the security properties are the only
    # file this build injects.
    $releaseFile = Join-Path $JavaHome "release"
    $release = if (Test-Path -LiteralPath $releaseFile) {
        (Get-FileHash -LiteralPath $releaseFile -Algorithm SHA256).Hash
    } else {
        $JavaHome.ToLowerInvariant()
    }
    $properties = (Get-FileHash -LiteralPath $SecurityPropertiesPath -Algorithm SHA256).Hash
    return "$PackageRelativeDir|$release|$properties"
}

function Copy-PackagedJre {
    param(
        [Parameter(Mandatory = $true)][string]$JavaHome,
        [Parameter(Mandatory = $true)][string]$PackageRelativeDir,
        [Parameter(Mandatory = $true)][string]$SecurityPropertiesPath
    )

    $dest = Join-Path $pkg $PackageRelativeDir
    $signature = Get-JrePackageSignature -JavaHome $JavaHome -PackageRelativeDir $PackageRelativeDir -SecurityPropertiesPath $SecurityPropertiesPath
    $stampPath = Join-Path $dest ".bandit-jre-signature"

    if ((Test-Path -LiteralPath $stampPath) -and (Test-Path -LiteralPath (Join-Path $dest "bin"))) {
        $existing = (Get-Content -LiteralPath $stampPath -Raw).Trim()
        if ($existing -eq $signature) {
            Write-Host "JRE ($PackageRelativeDir) unchanged, keeping the staged copy"
            return
        }
    }

    Write-Host "Copying JRE ($PackageRelativeDir)..."
    Write-Host "JRE source: $JavaHome"

    # robocopy copies a jre an order of magnitude faster than Copy-Item -Recurse
    # (thousands of tiny files), and /XD jmods skips jlink input that nothing at
    # runtime opens and that used to be copied only to be deleted again.
    $robocopy = Join-Path $env:SystemRoot "System32\robocopy.exe"
    if (Test-Path -LiteralPath $robocopy) {
        # /PURGE mirrors the tree, so a jdk upgrade cannot leave files from the
        # previous runtime behind inside the package.
        & $robocopy $JavaHome $dest /E /PURGE /MT:8 /NFL /NDL /NJH /NJS /NP /XD (Join-Path $JavaHome "jmods") | Out-Null
        # robocopy treats 0..7 as success (1 means files were copied)
        if ($LASTEXITCODE -ge 8) { throw "robocopy failed for $JavaHome -> $dest (exit code $LASTEXITCODE)" }
    } else {
        Copy-Item -Recurse $JavaHome $dest
        $jmods = Join-Path $dest "jmods"
        if (Test-Path $jmods) { Remove-Item -Recurse -Force $jmods }
    }

    $securityDir = Join-Path $dest "conf\security"
    New-Item -ItemType Directory -Force -Path $securityDir | Out-Null
    Copy-Item $SecurityPropertiesPath (Join-Path $securityDir "xbox.properties") -Force
    Set-Content -LiteralPath $stampPath -Value $signature -NoNewline -Encoding ascii
}

function Build-JavaBaseUwpFilesystemPatch {
    param(
        [Parameter(Mandatory = $true)][string]$JavaHome,
        [Parameter(Mandatory = $true)][string]$OutputJar,
        [Parameter(Mandatory = $true)][string]$WorkName
    )

    $javacExe = Join-Path $JavaHome "bin\javac.exe"
    if (-not (Test-Path $javacExe)) { throw "javac.exe not found at $javacExe; Java base UWP filesystem patch requires a JDK, not a JRE." }
    $runtimeJarExe = Join-Path $JavaHome "bin\jar.exe"
    if (-not (Test-Path $runtimeJarExe)) { $runtimeJarExe = $jarExe }
    $srcZip = Join-Path $JavaHome "lib\src.zip"
    if (-not (Test-Path $srcZip)) { throw "JDK source archive not found at $srcZip; Java base UWP filesystem patch cannot be generated." }
    $cacheJar = Join-Path $buildDir "$WorkName.jar"
    $stampPath = Join-Path $buildDir "$WorkName.stamp"
    $stamp = New-BuildStamp `
        -Values @("java_base_uwp_filesystem_patch", $JavaHome, (Get-FunctionBuildFingerprint -FunctionName "Build-JavaBaseUwpFilesystemPatch" -ScriptPath $PSCommandPath)) `
        -ContentFiles @((Join-Path $JavaHome "release")) `
        -ImmutableFiles @($srcZip)
    if (Test-BuildStampCurrent -StampPath $stampPath -Stamp $stamp -RequiredOutputs @($cacheJar)) {
        Copy-Item $cacheJar $OutputJar -Force
        Write-Host "Java base UWP filesystem patch up to date: $OutputJar"
        return
    }
    Write-Host "Building Java base UWP filesystem patch: $OutputJar"
    $javaBasePatchDir = Join-Path $buildDir $WorkName
    $javaBasePatchSrcDir = Join-Path $javaBasePatchDir "src"
    $javaBasePatchClassesDir = Join-Path $javaBasePatchDir "classes"
    Remove-Item -Recurse -Force $javaBasePatchDir -ErrorAction SilentlyContinue
    Ensure-Dir `
        (Join-Path $javaBasePatchSrcDir "java\io"), `
        (Join-Path $javaBasePatchSrcDir "sun\nio\fs"), `
        $javaBasePatchClassesDir
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $srcArchive = [System.IO.Compression.ZipFile]::OpenRead($srcZip)
    try {
        $fileEntry = $srcArchive.Entries | Where-Object { $_.FullName -eq "java.base/java/io/File.java" } | Select-Object -First 1
        if (-not $fileEntry) { throw "File.java not found inside $srcZip" }
        $reader = [System.IO.StreamReader]::new($fileEntry.Open())
        try {
            $fileSource = $reader.ReadToEnd()
        } finally {
            $reader.Dispose()
        }

        $windowsPathEntry = $srcArchive.Entries | Where-Object { $_.FullName -eq "java.base/sun/nio/fs/WindowsPath.java" } | Select-Object -First 1
        if (-not $windowsPathEntry) { throw "WindowsPath.java not found inside $srcZip" }
        $reader = [System.IO.StreamReader]::new($windowsPathEntry.Open())
        try {
            $windowsPathSource = $reader.ReadToEnd()
        } finally {
            $reader.Dispose()
        }

        $providerEntry = $srcArchive.Entries | Where-Object { $_.FullName -eq "java.base/sun/nio/fs/WindowsFileSystemProvider.java" } | Select-Object -First 1
        if (-not $providerEntry) { throw "WindowsFileSystemProvider.java not found inside $srcZip" }
        $reader = [System.IO.StreamReader]::new($providerEntry.Open())
        try {
            $providerSource = $reader.ReadToEnd()
        } finally {
            $reader.Dispose()
        }
    } finally {
        $srcArchive.Dispose()
    }
    $javaBasePatchSources = @()

    # jdk 17 calls the field fs, 21 and later FS
    $fsField = if ($fileSource.Contains("int nameMax = FS.getNameMax(dir.getPath());")) { "FS" }
        elseif ($fileSource.Contains("int nameMax = fs.getNameMax(dir.getPath());")) { "fs" }
        else { throw "File.java temp-file nameMax patch target not found for $JavaHome." }
    $oldFileLine = "            int nameMax = $fsField.getNameMax(dir.getPath());"
    $newFileBlock = @"
            int nameMax;
            try {
                nameMax = $fsField.getNameMax(dir.getPath());
            } catch (Throwable nameMaxFailure) {
                nameMax = 255;
            }
"@
    if (-not $fileSource.Contains($oldFileLine)) {
        throw "File.java temp-file nameMax patch target not found for $JavaHome."
    }
    $fileSource = $fileSource.Replace($oldFileLine, $newFileBlock)
    $fileSourcePath = Join-Path $javaBasePatchSrcDir "java\io\File.java"
    [System.IO.File]::WriteAllText($fileSourcePath, $fileSource)
    $javaBasePatchSources += $fileSourcePath

    $oldWindowsPathBlock = @'
        String rp = WindowsLinkSupport.getRealPath(this, Util.followLinks(options));
        return createFromNormalizedPath(getFileSystem(), rp);
'@
    $newWindowsPathBlock = @'
        try {
            String rp = WindowsLinkSupport.getRealPath(this, Util.followLinks(options));
            return createFromNormalizedPath(getFileSystem(), rp);
        } catch (IOException realPathFailure) {
            return (WindowsPath)toAbsolutePath().normalize();
        }
'@
    if (-not $windowsPathSource.Contains($oldWindowsPathBlock)) {
        throw "WindowsPath.java realpath patch target not found for $JavaHome."
    }
    $windowsPathSource = $windowsPathSource.Replace($oldWindowsPathBlock, $newWindowsPathBlock)
    $windowsPathSourcePath = Join-Path $javaBasePatchSrcDir "sun\nio\fs\WindowsPath.java"
    [System.IO.File]::WriteAllText($windowsPathSourcePath, $windowsPathSource)
    $javaBasePatchSources += $windowsPathSourcePath

    # Xbox UWP can allow real file creation while WindowsFileStore.create() throws
    # AccessDeniedException. That makes Files.isWritable(directory) incorrectly false.
    # For directories only, fall back to a real create/delete probe when volume metadata
    # cannot be queried. Keep normal ACL and file-readonly checks intact.
    $oldProviderWriteBlock = @'
            try {
                WindowsFileAttributes attrs = WindowsFileAttributes.get(file, true);
                if (!attrs.isDirectory() && attrs.isReadOnly())
                    throw new AccessDeniedException(
                        file.getPathForExceptionMessage(), null,
                        "DOS readonly attribute is set");
            } catch (WindowsException exc) {
                exc.rethrowAsIOException(file);
            }

            if (WindowsFileStore.create(file).isReadOnly()) {
                throw new AccessDeniedException(
                    file.getPathForExceptionMessage(), null, "Read-only file system");
            }
'@
    $newProviderWriteBlock = @'
            boolean isDirectory;
            try {
                WindowsFileAttributes attrs = WindowsFileAttributes.get(file, true);
                isDirectory = attrs.isDirectory();
                if (!isDirectory && attrs.isReadOnly())
                    throw new AccessDeniedException(
                        file.getPathForExceptionMessage(), null,
                        "DOS readonly attribute is set");
            } catch (WindowsException exc) {
                exc.rethrowAsIOException(file);
                return;
            }

            boolean readOnly;
            try {
                readOnly = WindowsFileStore.create(file).isReadOnly();
            } catch (IOException fileStoreFailure) {
                if (!isDirectory)
                    throw fileStoreFailure;

                Path writeProbe = Files.createTempFile(file, ".javauwp-write-probe-", ".tmp");
                try {
                    Files.delete(writeProbe);
                } catch (IOException cleanupFailure) {
                    cleanupFailure.addSuppressed(fileStoreFailure);
                    throw cleanupFailure;
                }
                readOnly = false;
            }

            if (readOnly) {
                throw new AccessDeniedException(
                    file.getPathForExceptionMessage(), null, "Read-only file system");
            }
'@
    if (-not $providerSource.Contains($oldProviderWriteBlock)) {
        throw "WindowsFileSystemProvider.java write-access patch target not found for $JavaHome."
    }
    $providerSource = $providerSource.Replace($oldProviderWriteBlock, $newProviderWriteBlock)
    $providerSourcePath = Join-Path $javaBasePatchSrcDir "sun\nio\fs\WindowsFileSystemProvider.java"
    [System.IO.File]::WriteAllText($providerSourcePath, $providerSource)
    $javaBasePatchSources += $providerSourcePath

    if ($providerSource -notmatch "javauwp-write-probe-" -or
        $providerSource -match "WindowsFileStore.create\(file\)\.isReadOnly\(\)\s*\)") {
        throw "WindowsFileSystemProvider.java write-access patch did not apply cleanly."
    }

    & $javacExe --patch-module "java.base=$javaBasePatchSrcDir" -d $javaBasePatchClassesDir $javaBasePatchSources
    if ($LASTEXITCODE -ne 0) { throw "Java base UWP filesystem patch compile failed" }
    Push-Location $javaBasePatchClassesDir
    & $runtimeJarExe cf $cacheJar .
    Pop-Location
    if ($LASTEXITCODE -ne 0) { throw "Java base UWP filesystem patch jar creation failed" }
    Set-BuildStamp -StampPath $stampPath -Stamp $stamp
    Copy-Item $cacheJar $OutputJar -Force
    Write-Host "Java base UWP filesystem patch: $OutputJar"
}

function Build-JavaZipfsRealpathPatch {
    param(
        [Parameter(Mandatory = $true)][string]$JavaHome,
        [Parameter(Mandatory = $true)][string]$OutputJar,
        [Parameter(Mandatory = $true)][string]$WorkName
    )

    Write-Host "Building Java ZipFS realpath patch: $OutputJar"
    $javacExe = Join-Path $JavaHome "bin\javac.exe"
    if (-not (Test-Path $javacExe)) { throw "javac.exe not found at $javacExe; Java ZipFS patch requires a JDK, not a JRE." }
    $runtimeJarExe = Join-Path $JavaHome "bin\jar.exe"
    if (-not (Test-Path $runtimeJarExe)) { $runtimeJarExe = $jarExe }
    $srcZip = Join-Path $JavaHome "lib\src.zip"
    if (-not (Test-Path $srcZip)) { throw "JDK source archive not found at $srcZip; Java ZipFS patch cannot be generated." }

    $cacheJar = Join-Path $buildDir "$WorkName.jar"
    $stampPath = Join-Path $buildDir "$WorkName.stamp"
    $stamp = New-BuildStamp `
        -Values @("java_zipfs_realpath_patch", $JavaHome, (Get-FunctionBuildFingerprint -FunctionName "Build-JavaZipfsRealpathPatch" -ScriptPath $PSCommandPath)) `
        -ContentFiles @((Join-Path $JavaHome "release")) `
        -ImmutableFiles @($srcZip)
    if (Test-BuildStampCurrent -StampPath $stampPath -Stamp $stamp -RequiredOutputs @($cacheJar)) {
        Copy-Item $cacheJar $OutputJar -Force
        Write-Host "Java ZipFS patch up to date: $OutputJar"
        return
    }

    $zipfsPatchDir = Join-Path $buildDir $WorkName
    $zipfsPatchSrcDir = Join-Path $zipfsPatchDir "src"
    $zipfsPatchClassesDir = Join-Path $zipfsPatchDir "classes"
    Remove-Item -Recurse -Force $zipfsPatchDir -ErrorAction SilentlyContinue
    Ensure-Dir (Join-Path $zipfsPatchSrcDir "jdk\nio\zipfs"), $zipfsPatchClassesDir

    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $srcArchive = [System.IO.Compression.ZipFile]::OpenRead($srcZip)
    try {
        $providerEntry = $srcArchive.Entries | Where-Object { $_.FullName -eq "jdk.zipfs/jdk/nio/zipfs/ZipFileSystemProvider.java" } | Select-Object -First 1
        if (-not $providerEntry) { throw "ZipFileSystemProvider.java not found inside $srcZip" }
        $reader = [System.IO.StreamReader]::new($providerEntry.Open())
        try {
            $providerSource = $reader.ReadToEnd()
        } finally {
            $reader.Dispose()
        }
    } finally {
        $srcArchive.Dispose()
    }

    $providerSource = $providerSource.Replace("uriToPath(uri).toRealPath()", "safeRealPath(uriToPath(uri))")
    $providerSource = $providerSource.Replace("zfpath.toRealPath()", "safeRealPath(zfpath)")
    $providerSource = $providerSource.Replace("PrivilegedExceptionAction<Path> action = tempPath::toRealPath;", "PrivilegedExceptionAction<Path> action = () -> safeRealPath(tempPath);")
    $providerSource = $providerSource.Replace("path.toRealPath()", "safeRealPath(path)")

    $helper = @'
    private static Path safeRealPath(Path path) throws IOException {
        try {
            return path.toRealPath();
        } catch (IOException realPathFailure) {
            return path.toAbsolutePath().normalize();
        }
    }

'@
    $insertAfter = "    }`r`n`r`n    @Override`r`n    public FileSystem newFileSystem"
    if (-not $providerSource.Contains($insertAfter)) {
        $insertAfter = "    }`n`n    @Override`n    public FileSystem newFileSystem"
    }
    if (-not $providerSource.Contains($insertAfter)) {
        throw "ZipFileSystemProvider.java patch insert point not found."
    }
    $insertIndex = $providerSource.IndexOf($insertAfter)
    if ($insertIndex -lt 0) {
        throw "ZipFileSystemProvider.java patch insert point not found."
    }
    $replacement = "    }`r`n`r`n$helper    @Override`r`n    public FileSystem newFileSystem"
    $providerSource = $providerSource.Substring(0, $insertIndex) + $replacement + $providerSource.Substring($insertIndex + $insertAfter.Length)

    if ($providerSource -notmatch "safeRealPath\(path\)" -or
        $providerSource -match "uriToPath\(uri\)\.toRealPath\(\)|zfpath\.toRealPath\(\)|tempPath::toRealPath") {
        throw "ZipFileSystemProvider.java realpath patch did not apply cleanly."
    }

    $providerSourcePath = Join-Path $zipfsPatchSrcDir "jdk\nio\zipfs\ZipFileSystemProvider.java"
    [System.IO.File]::WriteAllText($providerSourcePath, $providerSource)
    & $javacExe --patch-module "jdk.zipfs=$zipfsPatchSrcDir" -d $zipfsPatchClassesDir $providerSourcePath
    if ($LASTEXITCODE -ne 0) { throw "Java ZipFS patch compile failed" }
    Push-Location $zipfsPatchClassesDir
    & $runtimeJarExe cf $cacheJar .
    Pop-Location
    if ($LASTEXITCODE -ne 0) { throw "Java ZipFS patch jar creation failed" }
    Set-BuildStamp -StampPath $stampPath -Stamp $stamp
    Copy-Item $cacheJar $OutputJar -Force
    Write-Host "Java ZipFS patch: $OutputJar"
}

function Build-JavaDesktopUwpAwtPatch {
    param(
        [Parameter(Mandatory = $true)][string]$JavaHome,
        [Parameter(Mandatory = $true)][string]$OutputJar,
        [Parameter(Mandatory = $true)][string]$WorkName
    )

    Write-Host "Building Java desktop UWP AWT patch: $OutputJar"
    $javacExe = Join-Path $JavaHome "bin\javac.exe"
    if (-not (Test-Path $javacExe)) { throw "javac.exe not found at $javacExe; Java desktop UWP AWT patch requires a JDK, not a JRE." }
    $runtimeJarExe = Join-Path $JavaHome "bin\jar.exe"
    if (-not (Test-Path $runtimeJarExe)) { $runtimeJarExe = $jarExe }
    $srcZip = Join-Path $JavaHome "lib\src.zip"
    if (-not (Test-Path $srcZip)) { throw "JDK source archive not found at $srcZip; Java desktop UWP AWT patch cannot be generated." }

    $cacheJar = Join-Path $buildDir "$WorkName.jar"
    $stampPath = Join-Path $buildDir "$WorkName.stamp"
    $stamp = New-BuildStamp `
        -Values @("java_desktop_uwp_awt_patch", $JavaHome, (Get-FunctionBuildFingerprint -FunctionName "Build-JavaDesktopUwpAwtPatch" -ScriptPath $PSCommandPath)) `
        -ContentFiles @((Join-Path $JavaHome "release")) `
        -ImmutableFiles @($srcZip)
    if (Test-BuildStampCurrent -StampPath $stampPath -Stamp $stamp -RequiredOutputs @($cacheJar)) {
        Copy-Item $cacheJar $OutputJar -Force
        Write-Host "Java desktop UWP AWT patch up to date: $OutputJar"
        return
    }

    $desktopPatchDir = Join-Path $buildDir $WorkName
    $desktopPatchSrcDir = Join-Path $desktopPatchDir "src"
    $desktopPatchClassesDir = Join-Path $desktopPatchDir "classes"
    Remove-Item -Recurse -Force $desktopPatchDir -ErrorAction SilentlyContinue
    Ensure-Dir (Join-Path $desktopPatchSrcDir "sun\awt\windows"), $desktopPatchClassesDir

    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $srcArchive = [System.IO.Compression.ZipFile]::OpenRead($srcZip)
    try {
        $desktopEntry = $srcArchive.Entries | Where-Object { $_.FullName -eq "java.desktop/sun/awt/windows/WDesktopProperties.java" } | Select-Object -First 1
        if (-not $desktopEntry) { throw "WDesktopProperties.java not found inside $srcZip" }
        $reader = [System.IO.StreamReader]::new($desktopEntry.Open())
        try {
            $desktopSource = $reader.ReadToEnd()
        } finally {
            $reader.Dispose()
        }
    } finally {
        $srcArchive.Dispose()
    }

    $oldDesktopCall = "        getWindowsParameters();"
    $newDesktopCall = @'
        if (!Boolean.getBoolean("banditvault.awt.skipDesktopProperties")) {
            getWindowsParameters();
        }
'@
    if (-not $desktopSource.Contains($oldDesktopCall)) {
        throw "WDesktopProperties.java native desktop-properties call target not found for $JavaHome."
    }
    $desktopSource = $desktopSource.Replace($oldDesktopCall, $newDesktopCall)

    $desktopSourcePath = Join-Path $desktopPatchSrcDir "sun\awt\windows\WDesktopProperties.java"
    [System.IO.File]::WriteAllText($desktopSourcePath, $desktopSource)
    & $javacExe --patch-module "java.desktop=$desktopPatchSrcDir" -d $desktopPatchClassesDir $desktopSourcePath
    if ($LASTEXITCODE -ne 0) { throw "Java desktop UWP AWT patch compile failed" }
    Push-Location $desktopPatchClassesDir
    & $runtimeJarExe cf $cacheJar .
    Pop-Location
    if ($LASTEXITCODE -ne 0) { throw "Java desktop UWP AWT patch jar creation failed" }
    Set-BuildStamp -StampPath $stampPath -Stamp $stamp
    Copy-Item $cacheJar $OutputJar -Force
    Write-Host "Java desktop UWP AWT patch: $OutputJar"
}

function Resolve-SecureJarHandlerJar {
    param([Parameter(Mandatory = $true)][string]$Version)

    $relative = "cpw\mods\securejarhandler\$Version\securejarhandler-$Version.jar"
    $candidates = @(
        (Join-Path $gameDir "libraries\$relative"),
        (Join-Path $root ".local\pcgen\mc\libraries\$relative")
    )

    foreach ($candidate in $candidates) {
        if (Test-JarComplete $candidate) {
            return (Resolve-Path $candidate).Path
        }
    }

    $downloadPath = Join-Path $gameDir "libraries\$relative"
    $url = "https://maven.neoforged.net/releases/cpw/mods/securejarhandler/$Version/securejarhandler-$Version.jar"
    Save-RemoteFile -Uri $url -Path $downloadPath
    return (Resolve-Path $downloadPath).Path
}

function Build-SecureJarHandlerUwpPatch {
    param(
        [Parameter(Mandatory = $true)][string]$JavaHome,
        [Parameter(Mandatory = $true)][string]$Version,
        [Parameter(Mandatory = $true)][string]$OutputJar
    )

    Write-Host "Building securejarhandler UWP patch: $OutputJar"
    $javacExe = Join-Path $JavaHome "bin\javac.exe"
    if (-not (Test-Path $javacExe)) { throw "javac.exe not found at $javacExe; securejarhandler patch requires a JDK." }
    $runtimeJarExe = Join-Path $JavaHome "bin\jar.exe"
    if (-not (Test-Path $runtimeJarExe)) { $runtimeJarExe = $jarExe }

    $secureJar = Resolve-SecureJarHandlerJar -Version $Version
    $patchSourceRoot = Join-Path $root "patch\securejarhandler"
    $patchSources = @(Get-ChildItem -LiteralPath $patchSourceRoot -Recurse -Filter "*.java" | ForEach-Object { $_.FullName })
    if ($patchSources.Count -eq 0) {
        throw "securejarhandler patch sources missing: $patchSourceRoot"
    }

    $cacheJar = Join-Path $buildDir "securejarhandler_uwp_patch\$Version.jar"
    $stampPath = Join-Path $buildDir "securejarhandler_uwp_patch\$Version.stamp"
    $stamp = New-BuildStamp `
        -Values @("securejarhandler_uwp_patch", $Version, $JavaHome, (Get-FunctionBuildFingerprint -FunctionName "Build-SecureJarHandlerUwpPatch" -ScriptPath $PSCommandPath)) `
        -ContentFiles (@($patchSources)) `
        -DependencyFiles @($secureJar)
    if (Test-BuildStampCurrent -StampPath $stampPath -Stamp $stamp -RequiredOutputs @($cacheJar)) {
        Copy-Item $cacheJar $OutputJar -Force
        Write-Host "securejarhandler UWP patch up to date: $OutputJar"
        return
    }

    $patchDir = Join-Path $buildDir "securejarhandler_uwp_patch\$Version"
    $classesDir = Join-Path $patchDir "classes"
    Remove-Item -Recurse -Force $patchDir -ErrorAction SilentlyContinue
    Ensure-Dir $classesDir

    & $javacExe --release 21 -cp $secureJar -d $classesDir $patchSources
    if ($LASTEXITCODE -ne 0) { throw "securejarhandler UWP patch compile failed" }

    & $runtimeJarExe cf $cacheJar -C $classesDir .
    if ($LASTEXITCODE -ne 0) { throw "securejarhandler UWP patch jar creation failed" }
    Set-BuildStamp -StampPath $stampPath -Stamp $stamp
    Copy-Item $cacheJar $OutputJar -Force
    Write-Host "securejarhandler UWP patch: $OutputJar"
}

Enter-BuildPhase "stage-jre"
Write-Host "Copying JRE..."
$xboxSecurityProperties = Join-Path $root "xbox_security.properties"
Copy-Item $xboxSecurityProperties (Join-Path $pkg "xbox_security.properties") -Force
# -Phase compile stops before the (slow) runtime copies; the packaging run redoes
# them against the same cached inputs.
if ($Phase -ne "compile") {
    Copy-PackagedJre -JavaHome $jreSrc -PackageRelativeDir "jre" -SecurityPropertiesPath $xboxSecurityProperties
    Copy-PackagedJre -JavaHome $jre21Src -PackageRelativeDir "jre21" -SecurityPropertiesPath $xboxSecurityProperties
}
try {
    $jre17Src = Resolve-JavaHomeExact -MajorVersion 17
    if ($Phase -ne "compile") {
        Copy-PackagedJre -JavaHome $jre17Src -PackageRelativeDir "jre17" -SecurityPropertiesPath $xboxSecurityProperties
    }
    Build-JavaBaseUwpFilesystemPatch -JavaHome $jre17Src -OutputJar (Join-Path $pkg "java-base-uwp-filesystem-17.jar") -WorkName "java_base_uwp_filesystem_patch_17"
    Build-JavaZipfsRealpathPatch -JavaHome $jre17Src -OutputJar (Join-Path $pkg "java-zipfs-realpath-17.jar") -WorkName "java_zipfs_realpath_patch_17"
    Build-JavaDesktopUwpAwtPatch -JavaHome $jre17Src -OutputJar (Join-Path $pkg "java-desktop-uwp-awt-17.jar") -WorkName "java_desktop_uwp_awt_patch_17"
    Write-Host "Packaged Java 17 runtime for 1.18.x / 1.20.2-1.20.4 targets"
} catch {
    Add-BuildFailure -Stage "Java 17 JRE" -Target "javaRuntime=java17 targets" -Reason "$($_.Exception.Message). Needs JDK 17 on the build machine."
}
Enter-BuildPhase "java-patches"
Build-JavaBaseUwpFilesystemPatch -JavaHome $jreSrc -OutputJar (Join-Path $pkg "java-base-uwp-filesystem.jar") -WorkName "java_base_uwp_filesystem_patch_current"
Build-JavaBaseUwpFilesystemPatch -JavaHome $jre21Src -OutputJar (Join-Path $pkg "java-base-uwp-filesystem-21.jar") -WorkName "java_base_uwp_filesystem_patch_21"
Build-JavaZipfsRealpathPatch -JavaHome $jreSrc -OutputJar (Join-Path $pkg "java-zipfs-realpath.jar") -WorkName "java_zipfs_realpath_patch_current"
Build-JavaZipfsRealpathPatch -JavaHome $jre21Src -OutputJar (Join-Path $pkg "java-zipfs-realpath-21.jar") -WorkName "java_zipfs_realpath_patch_21"
Build-JavaDesktopUwpAwtPatch -JavaHome $jreSrc -OutputJar (Join-Path $pkg "java-desktop-uwp-awt.jar") -WorkName "java_desktop_uwp_awt_patch_current"
Build-JavaDesktopUwpAwtPatch -JavaHome $jre21Src -OutputJar (Join-Path $pkg "java-desktop-uwp-awt-21.jar") -WorkName "java_desktop_uwp_awt_patch_21"
Build-SecureJarHandlerUwpPatch -JavaHome $jre21Src -Version "3.0.8" -OutputJar (Join-Path $pkg "securejarhandler-uwp-patch.jar")

if ($Phase -eq "compile") {
    Write-BuildTimingSummary
    Write-Host ""
    Write-Host "Phase compile complete. Compiled outputs and Java patch jars are in $buildDir"
    exit 0
}

Enter-BuildPhase "stage-assets"
Write-Host "Copying UWP tile assets..."
$appxAssetSource = Join-Path $root "MC.Xbox\Assets\appx"
$appxAssetNames = @("StoreLogo.png", "Square44x44Logo.png", "Square150x150Logo.png", "Wide310x150Logo.png", "SplashScreen.png")
foreach ($name in $appxAssetNames) {
    $source = Join-Path $appxAssetSource $name
    if (-not (Test-Path $source)) { throw "Packaged tile asset missing: $source" }
    Copy-Item -Force $source (Join-Path $pkg "Assets\$name")
}

Enter-BuildPhase "pack-appx"
Write-Host "=== Packaging ==="

# One certificate, one Publisher, every build. See scripts/appx-signing.ps1.
. (Join-Path $root "scripts\appx-signing.ps1")
$manifestPublisher = $identityPublisher
$manifestName = $identityName
# The Edge certificate is chosen by the build, not by the environment: CI exports
# the BanditVault PFX for the normal package and must not leak into this one.
$resolvedSigningPfx = if ($signingPfxOverride) { $signingPfxOverride } else { $SigningPfxPath }
$resolvedSigningPassword = if ($signingPfxOverride) { $signingPfxPasswordOverride } else { $SigningPfxPassword }
$signing = Resolve-AppxSigningContext `
    -RepositoryRoot $root `
    -PfxPath $resolvedSigningPfx `
    -PfxPassword $resolvedSigningPassword `
    -ExpectedSubject $manifestPublisher `
    -AllowGenerate:(-not ($env:GITHUB_ACTIONS -eq 'true' -or $env:CI -eq 'true'))
Write-Host ("Signing certificate: {0} ({1})" -f $signing.Subject, $signing.Source)
Write-Host ("  thumbprint       {0}" -f $signing.Thumbprint)
Write-Host ("  valid until      {0}" -f $signing.NotAfter.ToString("yyyy-MM-dd"))
Write-Host ("  package family   {0}" -f (Get-AppxPackageFamilyName -Name $manifestName -Publisher $manifestPublisher))

$makeappx = Get-ChildItem "${sdkRoot}bin\$sdkVer\x64\makeappx.exe","${sdkRoot}bin\$sdkToolsFallbackVer\x64\makeappx.exe" -ErrorAction SilentlyContinue | Select-Object -First 1 -ExpandProperty FullName
if (-not $makeappx) {
    $cmd = Get-Command makeappx -ErrorAction SilentlyContinue
    if ($cmd) { $makeappx = $cmd.Source }
}
if (-not $makeappx) { throw "makeappx.exe not found. Add Windows SDK bin to PATH." }
$signtool = Get-ChildItem "${sdkRoot}bin\$sdkVer\x64\signtool.exe","${sdkRoot}bin\$sdkToolsFallbackVer\x64\signtool.exe" -ErrorAction SilentlyContinue | Select-Object -First 1 -ExpandProperty FullName
if (-not $signtool) { $signtool = "signtool" }

if (-not $SkipStopAppProcesses) {
    $lockPaths = if ($StopFileLockers) { @($appx) } else { @() }
    Stop-BuildBlockingProcesses `
        -PackageName $packageName `
        -RootPath $root `
        -PackageContentPath $pkg `
        -OutputPath $appx `
        -LockPaths $lockPaths
}

if ($StrictTargets -and ($SkipVersionManifests -or $SkipVersionCompat -or $script:BuildFailures.Count -gt 0)) {
    throw "Strict build requires every configured target before packaging"
}
if (-not $SkipVersionManifests -and -not $SkipVersionCompat) {
    & (Join-Path $root "scripts\validate-modern-version-matrix.ps1") -PackagePath $pkg
}
& $makeappx pack /d $pkg /p $appx /overwrite
if ($LASTEXITCODE -ne 0) { throw "MakeAppx failed" }
if ($StrictTargets) { & (Join-Path $root "scripts\validate-modern-version-matrix.ps1") -AppxPath $appx }

Write-Host "Signing $appx with $($signing.Subject) ..."
& $signtool sign /fd SHA256 /f $signing.PfxPath /p $signing.Password $appx | Write-Host
if ($LASTEXITCODE -ne 0) {
    throw "signtool failed to sign $appx with $($signing.PfxPath). Check that the PFX password is correct and that the certificate has not expired."
}

$signature = Get-AuthenticodeSignature -FilePath $appx
if ($signature.Status -eq 'HashMismatch' -or $signature.Status -eq 'NotSigned' -or -not $signature.SignerCertificate) {
    throw "The package signature did not validate after signing (status: $($signature.Status))."
}
if ($signature.SignerCertificate.Thumbprint -ne $signing.Thumbprint) {
    throw "The package was signed by $($signature.SignerCertificate.Thumbprint) instead of $($signing.Thumbprint). Refusing to publish a package with a different signing identity."
}
Write-Host ("Signed appx with {0} (signature status: {1})" -f $signing.Subject, $signature.Status)

# The console needs the public certificate to trust the package, so it always
# ships next to the package instead of being re-created on the build machine.
# Derived from the package path itself: $outDir is reused as a loop variable by
# the per-version compat mod build above, so it no longer points at the output
# directory by the time packaging finishes.
$appxCer = Join-Path (Split-Path -Parent $appx) $cerFileName
Export-AppxSigningCertificate -SigningContext $signing -CerPath $appxCer | Out-Null
Write-Host "Exported signing certificate: $appxCer"
if (-not (Test-Path $appx)) { throw "Appx package was not created" }

if (-not $KeepStaging) {
    Remove-Item -Recurse -Force $pkg -ErrorAction SilentlyContinue
    Write-Host "Removed staging package directory"
}

Write-BuildTimingSummary

Write-Host ""
Write-Host "=== Done ==="
Write-Host "Package: $appx"

if ($script:BuildFailures.Count -gt 0) {
    Write-Host ""
    Write-Host "=== $($script:BuildFailures.Count) target(s) skipped ==="
    $script:BuildFailures | Format-Table Stage, Target, Reason -AutoSize -Wrap | Out-String -Width 200 | Write-Host
    if ($StrictTargets) {
        exit 1
    }
}
} finally {
    $buildLock.Dispose()
}
