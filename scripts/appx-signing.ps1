# APPX signing identity resolution.
#
# The launcher is sideloaded on an Xbox through Device Portal, so the console can
# only install a package signed by a certificate it already trusts. A certificate
# generated fresh on every build breaks that in two ways:
#
#   * an update of the installed app is rejected, because the new package is
#     signed by a key the console has never seen (0x80070005 on Device Portal);
#   * a clean install is rejected too, until the matching .cer is imported on
#     the console, which is why the console just says it did not work.
#
# This file keeps one identity for every build: the PFX from
# signing/<DevCertificateFileName> that ships with the repository, unless a
# workflow provides a replacement PFX through APPX_CERT_PFX_PATH (decoded from
# the APPX_CERT_PFX_BASE64 secret) together with APPX_CERT_PASSWORD.

function Normalize-AppxDistinguishedName {
    param([string]$Value)

    if (-not $Value) { return "" }
    # compare "CN=BanditVault" and "CN=BanditVault, O=BanditVault" style subjects
    # without tripping over spacing, case or field order differences
    $fields = @($Value -split ',' | ForEach-Object { ($_ -replace '\s+', '').ToLowerInvariant() } |
        Where-Object { $_ } | Sort-Object)
    return ($fields -join ',')
}

function Read-AppxCertificateFromPfx {
    param(
        [Parameter(Mandatory = $true)][string]$PfxPath,
        [Parameter(Mandatory = $true)][string]$Password
    )

    $flags = [System.Security.Cryptography.X509Certificates.X509KeyStorageFlags]::EphemeralKeySet
    try {
        return [System.Security.Cryptography.X509Certificates.X509Certificate2]::new($PfxPath, $Password, $flags)
    } catch {
        # older runtimes cannot load an ephemeral key set from a pfx
        return [System.Security.Cryptography.X509Certificates.X509Certificate2]::new($PfxPath, $Password)
    }
}

function Test-AppxSigningCertificate {
    param(
        [Parameter(Mandatory = $true)]$Certificate,
        [string]$ExpectedSubject
    )

    if (-not $Certificate.HasPrivateKey) {
        throw "Signing certificate '$($Certificate.Subject)' has no private key. Export the PFX with its key, or use a different certificate."
    }
    if ($Certificate.NotAfter -lt (Get-Date).AddDays(1)) {
        throw "Signing certificate '$($Certificate.Subject)' expired on $($Certificate.NotAfter.ToString('u')). Every console that trusted the old key needs a new .cer, so regenerate the certificate deliberately and re-import it."
    }

    $eku = $Certificate.Extensions | Where-Object { $_.Oid.Value -eq '2.5.29.37' } | Select-Object -First 1
    if ($eku) {
        $text = $eku.Format($false)
        if ($text -notmatch '1\.3\.6\.1\.5\.5\.7\.3\.3') {
            throw "Signing certificate '$($Certificate.Subject)' is not valid for code signing (EKU: $text)."
        }
    }

    if ($ExpectedSubject -and
        (Normalize-AppxDistinguishedName $Certificate.Subject) -ne (Normalize-AppxDistinguishedName $ExpectedSubject)) {
        throw ("The signing certificate subject '$($Certificate.Subject)' does not match the package Publisher '$ExpectedSubject'. " +
            "The Publisher in AppxManifest.xml must match the certificate subject exactly, and changing it changes the package family name and orphans the LocalState data of the installed app.")
    }
}

function Resolve-AppxSigningContext {
    param(
        [Parameter(Mandatory = $true)][string]$RepositoryRoot,
        [string]$PfxPath,
        [string]$PfxPassword,
        [string]$ExpectedSubject,
        [switch]$AllowGenerate
    )

    $explicitPfx = $PfxPath
    if (-not $explicitPfx -and $env:APPX_CERT_PFX_PATH) { $explicitPfx = $env:APPX_CERT_PFX_PATH }

    $devPfx = Join-Path $RepositoryRoot $ProjectConfig.DevCertificateFileName
    $legacyPfx = Join-Path $RepositoryRoot (Join-Path $ProjectConfig.CertificateDir $ProjectConfig.CertificateFileName)

    $suppliedSource = "APPX_CERT_PFX_PATH"
    $suppliedPassword = $env:APPX_CERT_PASSWORD
    if ($PfxPath) {
        $suppliedSource = "-SigningPfxPath"
    }
    if ($PfxPassword) {
        $suppliedPassword = $PfxPassword
    }
    $devPassword = $PfxPassword
    if (-not $devPassword) {
        $devPassword = $ProjectConfig.DevCertificatePassword
    }
    $legacyPassword = $env:APPX_CERT_PASSWORD
    if (-not $legacyPassword) {
        $legacyPassword = $ProjectConfig.CertificatePassword
    }

    $candidates = New-Object System.Collections.Generic.List[object]
    if (-not [string]::IsNullOrWhiteSpace($explicitPfx)) {
        $candidates.Add([pscustomobject]@{
            Path        = $explicitPfx
            Source      = $suppliedSource
            Password    = $suppliedPassword
            Required    = $true
            Description = "the PFX supplied for this build"
        })
    }
    $candidates.Add([pscustomobject]@{
        Path        = $devPfx
        Source      = "signing/$($ProjectConfig.DevCertificateFileName)"
        Password    = $devPassword
        Required    = $false
        Description = "the certificate that ships with the repository"
    })
    $candidates.Add([pscustomobject]@{
        Path        = $legacyPfx
        Source      = "$($ProjectConfig.CertificateDir)/$($ProjectConfig.CertificateFileName)"
        Password    = $legacyPassword
        Required    = $false
        Description = "a leftover local dev certificate"
    })

    foreach ($candidate in $candidates) {
        if (-not $candidate.Path -or -not (Test-Path -LiteralPath $candidate.Path)) {
            if ($candidate.Required) {
                throw "Signing PFX not found: $($candidate.Path). Point APPX_CERT_PFX_PATH at a PFX, or restore $($ProjectConfig.DevCertificateFileName)."
            }
            continue
        }

        try {
            $certificate = Read-AppxCertificateFromPfx -PfxPath $candidate.Path -Password $candidate.Password
        } catch {
            if ($candidate.Required) {
                throw "Could not open the signing PFX '$($candidate.Path)' with the supplied password. Check APPX_CERT_PFX_BASE64 / APPX_CERT_PASSWORD."
            }
            Write-Host "Skipping $($candidate.Description): $($_.Exception.Message)"
            continue
        }

        Test-AppxSigningCertificate -Certificate $certificate -ExpectedSubject $ExpectedSubject

        return [pscustomobject]@{
            PfxPath     = (Resolve-Path -LiteralPath $candidate.Path).Path
            Password    = $candidate.Password
            Certificate = $certificate
            Subject     = $certificate.Subject
            Thumbprint  = $certificate.Thumbprint
            NotAfter    = $certificate.NotAfter
            Generated   = $false
            Source      = $candidate.Source
        }
    }

    $inCi = $env:GITHUB_ACTIONS -eq 'true' -or $env:CI -eq 'true' -or $env:TF_BUILD
    if (-not $AllowGenerate -or $inCi) {
        throw @"
No APPX signing certificate was found, and this build refuses to invent one.

  Expected a PFX at : $devPfx
  Or set            : APPX_CERT_PFX_PATH (+ APPX_CERT_PASSWORD)

Every build must be signed by the same certificate, otherwise the console rejects
both updates of the installed app (0x80070005) and fresh installs of the new
package. Restore the committed certificate, or configure the
APPX_CERT_PFX_BASE64 / APPX_CERT_PASSWORD repository secrets.
"@
    }

    # Local-only escape hatch. The result is written to staging/certs so the next
    # local build reuses it instead of rotating the key again.
    $certDir = Join-Path $RepositoryRoot $ProjectConfig.CertificateDir
    New-Item -ItemType Directory -Force -Path $certDir | Out-Null
    $generatedPath = Join-Path $certDir $ProjectConfig.CertificateFileName
    $subject = if ($ExpectedSubject) { $ExpectedSubject } else { $ProjectConfig.DefaultCertificateSubject }
    Write-Warning "No signing certificate found. Generating a local self-signed certificate '$subject' at $generatedPath. Import its .cer on the console once, and never let CI do this."

    $newCertificate = New-SelfSignedCertificate -Type CodeSigningCert -Subject $subject `
        -KeyUsage DigitalSignature -CertStoreLocation "Cert:\CurrentUser\My" `
        -KeyExportPolicy Exportable -NotAfter (Get-Date).AddYears(10) `
        -TextExtension @("2.5.29.37={text}1.3.6.1.5.5.7.3.3","2.5.29.19={text}")
    Export-PfxCertificate -Cert $newCertificate -FilePath $generatedPath `
        -Password (ConvertTo-SecureString $ProjectConfig.CertificatePassword -AsPlainText -Force) | Out-Null

    return [pscustomobject]@{
        PfxPath     = $generatedPath
        Password    = $ProjectConfig.CertificatePassword
        Certificate = $newCertificate
        Subject     = $newCertificate.Subject
        Thumbprint  = $newCertificate.Thumbprint
        NotAfter    = $newCertificate.NotAfter
        Generated   = $true
        Source      = "locally generated"
    }
}

function Export-AppxSigningCertificate {
    param(
        [Parameter(Mandatory = $true)]$SigningContext,
        [Parameter(Mandatory = $true)][string]$CerPath
    )

    $directory = Split-Path $CerPath -Parent
    if ($directory) { New-Item -ItemType Directory -Force -Path $directory | Out-Null }
    [System.IO.File]::WriteAllBytes($CerPath, $SigningContext.Certificate.RawData)
    return $CerPath
}

function ConvertTo-AppxBase32 {
    param(
        [Parameter(Mandatory = $true)][byte[]]$Bytes,
        [int]$Length = 13
    )

    # Crockford base32, not RFC 4648: Microsoft's publisher id alphabet contains
    # 0,1,8,9 and omits i,l,o,u, and only this one reproduces the well-known
    # Microsoft id. A package family name keeps the first 13 characters.
    $alphabet = '0123456789abcdefghjkmnpqrstvwxyz'
    $builder = New-Object System.Text.StringBuilder
    $bits = 0
    $value = 0
    foreach ($byte in $Bytes) {
        $value = ($value -shl 8) -bor $byte
        $bits += 8
        while ($bits -ge 5) {
            [void]$builder.Append($alphabet[($value -shr ($bits - 5)) -band 31])
            $bits -= 5
        }
    }
    if ($bits -gt 0) {
        [void]$builder.Append($alphabet[($value -shl (5 - $bits)) -band 31])
    }
    $encoded = $builder.ToString()
    if ($encoded.Length -gt $Length) { $encoded = $encoded.Substring(0, $Length) }
    return $encoded
}

function Get-AppxPackageFamilyName {
    param(
        [Parameter(Mandatory = $true)][string]$Name,
        [Parameter(Mandatory = $true)][string]$Publisher
    )

    # publisher id: base32 of the first 8 bytes of SHA256 over the UTF-16LE
    # publisher string, which is how the package family name is derived
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        $hash = $sha.ComputeHash([System.Text.Encoding]::Unicode.GetBytes($Publisher))
    } finally {
        $sha.Dispose()
    }
    $id = ConvertTo-AppxBase32 -Bytes $hash[0..7]
    return "$Name`_$id"
}
