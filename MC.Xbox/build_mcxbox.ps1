param(
    [string]$OutputDir,
    [Parameter(Mandatory = $true)][string]$JavaHome,
    [string]$ReleaseChannel = "stable"
)

# Compiles MC.Xbox.exe. This lives in its own script (like mouse_support and
# glfw_shim) so the incremental stamp covers only the native build inputs:
# editing the packaging half of build.ps1 no longer forces an 11 minute
# recompile of the launcher.
$ErrorActionPreference = "Stop"

. (Join-Path (Split-Path $PSScriptRoot -Parent) "scripts\common.ps1")

$root = Resolve-RepoRoot
if (-not $OutputDir) {
    $OutputDir = Join-Path (Get-ConfigPath "BuildDir") "MC.Xbox"
}
$OutputDir = (New-Item -ItemType Directory -Force -Path $OutputDir).FullName
$exePath = Join-Path $OutputDir "MC.Xbox.exe"

$tools = Resolve-VSTools
$sdk = Resolve-WindowsSdk
$sdkRoot = $sdk.Root
$sdkVer = $sdk.Version

Write-Host "=== Generating runtime_config.h ==="
# Token-substitute runtime_config.h.in into the output dir. App.cpp picks it up
# via the INCLUDE path below. Regenerated every build so the header always
# matches the currently selected MC version.
$runtimeConfigTemplate = Join-Path $PSScriptRoot "runtime_config.h.in"
$runtimeConfigOutput = Join-Path $OutputDir "runtime_config.h"
if (-not (Test-Path $runtimeConfigTemplate)) { throw "runtime_config.h.in not found at $runtimeConfigTemplate" }
$runtimeConfigContent = [System.IO.File]::ReadAllText($runtimeConfigTemplate)
$runtimeConfigContent = $runtimeConfigContent.Replace('@@MC_VERSION@@',           $ProjectConfig.MinecraftVersion)
$runtimeConfigContent = $runtimeConfigContent.Replace('@@FABRIC_LOADER_VERSION@@', $ProjectConfig.FabricLoaderVersion)
$runtimeConfigContent = $runtimeConfigContent.Replace('@@MC_ASSET_INDEX@@',       $ProjectConfig.MinecraftAssetIndex)
$runtimeConfigContent = $runtimeConfigContent.Replace('@@RELEASE_CHANNEL@@',      $ReleaseChannel)
if ($runtimeConfigContent -match '@@[A-Z_]+@@') { throw "runtime_config.h still contains unsubstituted tokens after generation: $($Matches[0])" }
[System.IO.File]::WriteAllText($runtimeConfigOutput, $runtimeConfigContent)
Write-Host "runtime_config.h written for MC $($ProjectConfig.MinecraftVersion) / fabric-loader $($ProjectConfig.FabricLoaderVersion) / asset index $($ProjectConfig.MinecraftAssetIndex)"

$sources = @(
    Get-ChildItem $PSScriptRoot -Recurse -File -Include *.cpp, *.c, *.h, *.hpp
    Get-ChildItem (Join-Path $root "mouse_support") -Recurse -File -Include *.cpp, *.h
) | Select-Object -ExpandProperty FullName

$stampPath = Join-Path $OutputDir "MC.Xbox.stamp"
$stamp = New-BuildStamp `
    -Values @("mc_xbox_exe", $tools.ClExe, $sdkVer, $JavaHome, ($CommonClFlags -join " ")) `
    -ContentFiles (@($PSCommandPath, $runtimeConfigOutput) + $sources)

if (Test-BuildStampCurrent -StampPath $stampPath -Stamp $stamp -RequiredOutputs @($exePath)) {
    Write-Host "MC.Xbox.exe up to date, skipping compile."
    return
}

Write-Host "=== Building MC.Xbox.exe ==="
$env:INCLUDE = "$OutputDir;$($tools.MsvcRoot)\include;${sdkRoot}Include\$sdkVer\ucrt;${sdkRoot}Include\$sdkVer\shared;${sdkRoot}Include\$sdkVer\um;${sdkRoot}Include\$sdkVer\winrt;${sdkRoot}Include\$sdkVer\cppwinrt;$JavaHome\include;$JavaHome\include\win32"
$env:LIB = "$($tools.MsvcRoot)\lib\x64;${sdkRoot}Lib\$sdkVer\ucrt\x64;${sdkRoot}Lib\$sdkVer\um\x64"

# cl.exe writes its banner and some diagnostics to stderr, and with
# $ErrorActionPreference = 'Stop' Windows PowerShell turns any native stderr line
# into a terminating NativeCommandError. Relax the preference for this one call,
# keep the full output next to the build notes, and decide on the exit code.
$compileLog = Join-Path $root "staging\notes\compile-mcxbox.log"
New-Item -ItemType Directory -Force -Path (Split-Path -Parent $compileLog) | Out-Null
$previousPreference = $ErrorActionPreference
$ErrorActionPreference = "Continue"

Push-Location $PSScriptRoot
try {
& $tools.ClExe App.cpp launch\app_globals.cpp common\launcher_common.cpp common\i18n.cpp common\crash_report.cpp common\startup_timer.cpp common\startup_report.cpp mods\mod_defaults.cpp mods\mod_source.cpp mods\curseforge.cpp mods\manual_downloads.cpp mods\modpack_io.cpp mods\world_io.cpp net\http_client.cpp net\update_check.cpp profiles\profiles.cpp net\html_translate.cpp net\remote_file_server.cpp net\web_relay_server.cpp auth\minecraft_auth.cpp ui\launcher_ui.cpp ui\launcher_mouse.cpp ui\mods_ui_globals.cpp mods\mods_browser.cpp launch\runtime_manager.cpp launch\minecraft_launch.cpp launch\launch_internal.cpp launch\loaders\loader_common.cpp launch\loaders\loader.cpp launch\loaders\fabric.cpp launch\loaders\neoforge.cpp launch\loaders\forge.cpp launch\loaders\cleanroom.cpp telemetry\telemetry.cpp telemetry\crash_fingerprint.cpp telemetry\crash_parse.cpp telemetry\compat_feed.cpp third_party\miniz\miniz.c /std:c++17 /EHsc $CommonClFlags /O2 /GL /Gw /MP /arch:AVX2 /DNDEBUG /D_UNICODE /DUNICODE /D_WIN32_WINNT=0x0A00 /D_SILENCE_EXPERIMENTAL_COROUTINE_DEPRECATION_WARNINGS /DMINIZ_NO_STDIO /DMINIZ_NO_TIME /I. /Icommon /Inet /Iauth /Iui /Imods /Iprofiles /Ilaunch /Ilaunch\loaders /Itelemetry /I..\mouse_support /Fo"$OutputDir\" `
    /DWINAPI_FAMILY=WINAPI_FAMILY_APP `
    /link /LTCG /SUBSYSTEM:WINDOWS /ENTRY:wWinMainCRTStartup /MACHINE:X64 `
    /OUT:"$exePath" kernel32.lib shell32.lib runtimeobject.lib windowsapp.lib ole32.lib oleaut32.lib d2d1.lib dwrite.lib d3d11.lib dxgi.lib windowscodecs.lib winhttp.lib bcrypt.lib ws2_32.lib *>&1 | Tee-Object -FilePath $compileLog | Out-Host
    $compileExitCode = $LASTEXITCODE
} finally {
    Pop-Location
    $ErrorActionPreference = $previousPreference
}
if ($compileExitCode -ne 0) {
    $logLines = @(Get-Content -LiteralPath $compileLog -ErrorAction SilentlyContinue)
    # GitHub keeps only the last lines of a failed step as annotations and those are
    # usually warnings from a file that compiled fine, so print the real errors last.
    $errorLines = @($logLines | Where-Object { $_ -match ': (error|fatal error) [A-Z]+\d+:' } | Select-Object -First 8)
    foreach ($line in $errorLines) { Write-Host "COMPILE ERROR: $line" }
    $tail = @($logLines | Select-Object -Last 20)
    $detail = if ($tail.Count -gt 0) { [Environment]::NewLine + ($tail -join [Environment]::NewLine) } else { "" }
    throw "Compile failed (cl exit $compileExitCode).$detail"
}
Set-BuildStamp -StampPath $stampPath -Stamp $stamp
Write-Host "MC.Xbox.exe built -> $exePath"
