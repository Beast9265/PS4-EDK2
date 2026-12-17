<#
.SYNOPSIS
  Signs the driver folders of a release for the CKS build.

.DESCRIPTION
  Run on the Windows signing machine.  For each driver folder (one with an .inf) under -Release:
    - signs every .sys and .dll with PS4DrvSign (SHA-256, the chain up to PS4DrvRoot included)
    - makes the catalog named by the INF's CatalogFile and signs it
  A folder that has its catalog is installed as it is by install.ps1: the PS4 then needs
  neither test-signing nor a certificate of its own.

  Sign the CKS release only.  The test-signing release stays unsigned, and its install.ps1
  signs on the PS4 as before.

.EXAMPLE
  .\Sign-Ps4Drivers.ps1 -Release D:\release\PS4-Windows-Drivers-CKS -Pfx D:\keys\PS4DrvSign.pfx
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $Release,
    [Parameter(Mandatory)] [string] $Pfx,
    # RFC 3161 time-stamp server.  With a time stamp the signatures stay valid after
    # PS4DrvSign expires (3 years); without one, renew and re-sign before it does.
    [string] $TimestampServer
)
$ErrorActionPreference = 'Stop'

# CI passes the passphrase in PS4_SIGN_PFX_PASSWORD (a repository secret); by hand it is asked for
$pw = if ($env:PS4_SIGN_PFX_PASSWORD) { ConvertTo-SecureString $env:PS4_SIGN_PFX_PASSWORD -AsPlainText -Force }
      else { Read-Host -AsSecureString "Passphrase for $Pfx" }
$cert = Import-PfxCertificate -FilePath $Pfx -CertStoreLocation Cert:\CurrentUser\My -Password $pw
try {
    if (-not ($cert.EnhancedKeyUsageList.ObjectId -contains '1.3.6.1.5.5.7.3.3')) {
        throw "$($cert.Subject) is not a code-signing certificate"
    }
    $sign = @{ Certificate = $cert; HashAlgorithm = 'SHA256'; IncludeChain = 'All' }
    if ($TimestampServer) { $sign.TimestampServer = $TimestampServer }

    foreach ($inf in Get-ChildItem $Release -Recurse -Filter *.inf) {
        $dir = $inf.DirectoryName
        $catName = (Select-String -Path $inf.FullName -Pattern '^\s*CatalogFile\s*=\s*(\S+)' |
            Select-Object -First 1).Matches.Groups[1].Value
        if (-not $catName) { throw "$($inf.Name): no CatalogFile" }
        $cat = Join-Path $dir $catName
        if (Test-Path $cat) { continue }   # two INFs share one catalog (ps4gpu, ps4hda)

        Write-Host "== $dir"
        foreach ($pe in Get-ChildItem $dir -File | Where-Object Extension -in '.sys', '.dll') {
            $r = Set-AuthenticodeSignature -FilePath $pe.FullName @sign
            if ($r.Status -ne 'Valid') { throw "$($pe.Name): $($r.StatusMessage)" }
            Write-Host "  signed $($pe.Name)"
        }
        # AdapterConfigRecord2 pins the entire signed file, including its certificate.
        if ($catName -eq 'ps4gpu.cat') {
            foreach ($suffix in '', '32') {
                $config = Join-Path $dir "amdgpu_wddm_d3d11$suffix.config"
                $bytes = [IO.File]::ReadAllBytes($config)
                if ($bytes.Length -ne 132 -or [BitConverter]::ToUInt32($bytes, 0) -ne 0x4334314D -or
                    [BitConverter]::ToUInt32($bytes, 4) -ne 2 -or [BitConverter]::ToUInt32($bytes, 8) -ne 132) {
                    throw "Unsupported adapter config: $config"
                }
                $offset = 68
                foreach ($module in 'dxvk', 'radv_d3d11') {
                    $dll = Join-Path $dir "amdgpu_wddm_$module$suffix.dll"
                    $hash = (Get-FileHash -LiteralPath $dll -Algorithm SHA256).Hash
                    for ($i = 0; $i -lt 64; $i += 2) {
                        $bytes[$offset] = [Convert]::ToByte($hash.Substring($i, 2), 16)
                        $offset++
                    }
                }
                [IO.File]::WriteAllBytes($config, $bytes)
            }
        }
        New-FileCatalog -Path $dir -CatalogFilePath $cat -CatalogVersion 2.0 | Out-Null
        $r = Set-AuthenticodeSignature -FilePath $cat @sign
        if ($r.Status -ne 'Valid') { throw "${catName}: $($r.StatusMessage)" }
        Write-Host "  catalog $catName"
    }
} finally {
    Remove-Item "Cert:\CurrentUser\My\$($cert.Thumbprint)" -DeleteKey -ErrorAction SilentlyContinue
}
