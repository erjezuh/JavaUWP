# Validates a built APPX before it is uploaded or installed on a console.
#
# Everything here is a condition Device Portal enforces silently: a package that
# fails any of these checks is either rejected with 0x80070005 or, on the Xbox
# shell, with the generic "for some reason it didn't work" dialog.

param(
    [Parameter(Mandatory = $true)][string]$AppxPath,
    [string]$CerPath,
    [string]$SigningPfxPath = $env:APPX_CERT_PFX_PATH,
    [string]$SigningPfxPassword = $env:APPX_CERT_PASSWORD,
    [string]$ExpectedName,
    [string]$ExpectedPublisher,
    [string]$ExpectedVersion,
    [string]$ExpectedArchitecture = "x64",
    # Pins the package family name, which is what decides whether an install
    # updates the existing app or replaces it with a stranger that cannot see its
    # LocalState.
    [string]$ExpectedPackageFamilyName,
    [switch]$SkipUnpack
)

$ErrorActionPreference = "Stop"

. (Join-Path $PSScriptRoot "common.ps1")
. (Join-Path $PSScriptRoot "appx-signing.ps1")

function Assert-Check {
    param(
        [bool]$Condition,
        [string]$Message
    )

    if (-not $Condition) {
        # GitHub surfaces workflow commands as check annotations, which is the
        # only failure detail available when the job log is not reachable.
        Write-Host "::error title=APPX validation::$Message"
        throw "APPX validation failed: $Message"
    }
    Write-Host "  ok  $Message"
}

if (-not (Test-Path -LiteralPath $AppxPath)) { throw "APPX not found: $AppxPath" }
$AppxPath = (Resolve-Path -LiteralPath $AppxPath).Path
Write-Host "Validating $AppxPath"

function Resolve-MakeAppx {
    $candidates = New-Object System.Collections.Generic.List[string]
    try {
        $sdk = Resolve-WindowsSdk
        foreach ($file in (Get-ChildItem (Join-Path $sdk.Root "bin") -Directory -ErrorAction SilentlyContinue |
            Sort-Object Name -Descending)) {
            $candidates.Add((Join-Path $file.FullName "x64\makeappx.exe"))
        }
    } catch {
        Write-Host "  note $($_.Exception.Message)"
    }
    $kits = Join-Path ${env:ProgramFiles(x86)} "Windows Kits\10\bin"
    foreach ($file in (Get-ChildItem $kits -Directory -ErrorAction SilentlyContinue | Sort-Object Name -Descending)) {
        $candidates.Add((Join-Path $file.FullName "x64\makeappx.exe"))
    }
    $command = Get-Command makeappx -ErrorAction SilentlyContinue
    if ($command) { $candidates.Add($command.Source) }

    foreach ($candidate in $candidates) {
        if ($candidate -and (Test-Path -LiteralPath $candidate)) { return $candidate }
    }
    return $null
}

$makeappx = Resolve-MakeAppx
Write-Host "  makeappx $makeappx"

if (-not $SkipUnpack) {
    if (-not $makeappx) { throw "makeappx.exe not found, so the package contents cannot be checked." }

    $unpackRoot = Join-Path ([System.IO.Path]::GetTempPath()) ("appx-validate-" + [guid]::NewGuid().ToString('N'))
    try {
        & $makeappx unpack /p $AppxPath /d $unpackRoot | Out-Host
        if ($LASTEXITCODE -ne 0) { throw "makeappx unpack failed with exit code $LASTEXITCODE" }

        $manifestPath = Join-Path $unpackRoot "AppxManifest.xml"
        Assert-Check (Test-Path -LiteralPath $manifestPath) "AppxManifest.xml is present at the package root"

        $manifest = New-Object System.Xml.XmlDocument
        $manifest.Load($manifestPath)
        $identity = $manifest.Package.Identity

        $name = [string]$identity.Name
        $publisher = [string]$identity.Publisher
        $version = [string]$identity.Version
        $architecture = [string]$identity.ProcessorArchitecture

        $family = Get-AppxPackageFamilyName -Name $name -Publisher $publisher
        Write-Host "  identity $name | $publisher | $version | $architecture"
        Write-Host "  package family name $family"

        if ($ExpectedName) { Assert-Check ($name -eq $ExpectedName) "package identity name is $ExpectedName" }
        if ($ExpectedPublisher) {
            Assert-Check ((Normalize-AppxDistinguishedName $publisher) -eq (Normalize-AppxDistinguishedName $ExpectedPublisher)) "publisher matches $ExpectedPublisher"
        }
        if ($ExpectedVersion) { Assert-Check ($version -eq $ExpectedVersion) "package version is $ExpectedVersion" }
        if ($ExpectedArchitecture) { Assert-Check ($architecture -eq $ExpectedArchitecture) "processor architecture is $ExpectedArchitecture" }
        if ($ExpectedPackageFamilyName) {
            Assert-Check ($family -eq $ExpectedPackageFamilyName) "package family name is $ExpectedPackageFamilyName"
        }

        $versionParts = $version -split '\.'
        Assert-Check ($versionParts.Count -eq 4) "package version has four numeric fields"
        foreach ($part in $versionParts) {
            $value = 0
            Assert-Check ([int]::TryParse($part, [ref]$value) -and $value -ge 0 -and $value -le 65535) "version field $part is inside 0..65535"
        }

        # Xbox dev mode runs x64 packages only, and needs the entry point that the
        # manifest names to exist inside the package.
        $application = $manifest.Package.Applications.Application | Select-Object -First 1
        Assert-Check ($null -ne $application) "manifest declares an application"
        $executable = [string]$application.Executable
        Assert-Check (-not [string]::IsNullOrWhiteSpace($executable)) "application executable is declared"
        Assert-Check (Test-Path -LiteralPath (Join-Path $unpackRoot $executable)) "declared executable $executable is inside the package"

        $required = @(
            "AppxManifest.xml",
            "Assets\StoreLogo.png",
            "Assets\Square44x44Logo.png",
            "Assets\Square150x150Logo.png",
            "Assets\Wide310x150Logo.png",
            "Assets\SplashScreen.png",
            "natives\glfw.dll",
            "natives\mouse_support.dll"
        )
        foreach ($file in $required) {
            Assert-Check (Test-Path -LiteralPath (Join-Path $unpackRoot $file)) "package contains $file"
        }

        # The build certificate's private key must never travel with the package.
        # Filter on the extension instead of -Include: with -LiteralPath,
        # PowerShell silently ignores -Include and would hand back every file.
        $keyExtensions = @(".pfx", ".p12", ".snk", ".key")
        $keyFiles = @(Get-ChildItem -LiteralPath $unpackRoot -Recurse -File -ErrorAction SilentlyContinue |
            Where-Object { $keyExtensions -contains $_.Extension.ToLowerInvariant() })
        $keyList = ($keyFiles | ForEach-Object { $_.FullName.Substring($unpackRoot.Length).TrimStart('\') }) -join ", "
        Assert-Check ($keyFiles.Count -eq 0) ("package contains no private key material" + $(if ($keyList) { ": $keyList" } else { "" }))

        # The staged runtimes are copied in bulk, so check the launcher's own entry
        # points: a jre without bin\java.exe installs and then cannot start.
        foreach ($runtime in @("jre", "jre21")) {
            Assert-Check (Test-Path -LiteralPath (Join-Path $unpackRoot "$runtime\bin\java.exe")) "package contains $runtime\bin\java.exe"
            Assert-Check (Test-Path -LiteralPath (Join-Path $unpackRoot "$runtime\conf\security\xbox.properties")) "package contains the $runtime Xbox security properties"
        }

        # A missing VCLibs framework package is the classic "installs, then dies at
        # activation" case, so report what the manifest asks for.
        $dependencies = @($manifest.Package.Dependencies.PackageDependency | Where-Object { $_ })
        foreach ($dependency in $dependencies) {
            Write-Host ("  note framework dependency {0} {1}+" -f $dependency.Name, $dependency.MinVersion)
        }
    } finally {
        Remove-Item -Recurse -Force $unpackRoot -ErrorAction SilentlyContinue
    }
}

$signature = Get-AuthenticodeSignature -FilePath $AppxPath
Write-Host ("  signature status {0}" -f $signature.Status)
Assert-Check ($signature.Status -ne 'NotSigned') "package is signed"
Assert-Check ($signature.Status -ne 'HashMismatch') "package signature hash matches its contents"
Assert-Check ($null -ne $signature.SignerCertificate) "package signature carries a signer certificate"

$signer = $signature.SignerCertificate
Write-Host ("  signer {0}" -f $signer.Subject)
Write-Host ("  thumbprint {0}" -f $signer.Thumbprint)
Write-Host ("  valid until {0:yyyy-MM-dd}" -f $signer.NotAfter)
Assert-Check ($signer.NotAfter -gt (Get-Date)) "signer certificate has not expired"

if ($ExpectedPublisher) {
    Assert-Check ((Normalize-AppxDistinguishedName $signer.Subject) -eq (Normalize-AppxDistinguishedName $ExpectedPublisher)) "signer subject equals the manifest publisher"
}

if ($SigningPfxPath -and (Test-Path -LiteralPath $SigningPfxPath)) {
    $password = $SigningPfxPassword
    if (-not $password) { $password = $ProjectConfig.DevCertificatePassword }
    $expected = Read-AppxCertificateFromPfx -PfxPath $SigningPfxPath -Password $password
    Assert-Check ($signer.Thumbprint -eq $expected.Thumbprint) "package is signed by the build certificate"
}

if ($CerPath) {
    Assert-Check (Test-Path -LiteralPath $CerPath) "public certificate $CerPath exists next to the package"
    # This .cer is what a user imports into Trusted People. If it is not the very
    # certificate that signed the package, the console answers 0x800B0109.
    $publicCert = [System.Security.Cryptography.X509Certificates.X509Certificate2]::new((Resolve-Path -LiteralPath $CerPath).Path)
    Assert-Check ($publicCert.Thumbprint -eq $signer.Thumbprint) "the exported .cer is the certificate that signed the package"
}

Write-Host "APPX validation passed."
