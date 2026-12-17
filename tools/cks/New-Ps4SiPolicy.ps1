<#
.SYNOPSIS
  Builds SiPolicy.p7b for the CKS build of the PS4 drivers.

.DESCRIPTION
  Run on a Windows signing machine (Windows 10/11 with the ConfigCI module and signtool from the
  Windows SDK), never on the PS4.

  The policy:
    - starts from Microsoft's DefaultWindows example, so every inbox and WHQL driver still loads
    - turns user-mode code integrity off: it limits kernel drivers only, applications are untouched
    - adds PS4DrvRoot.crt as a kernel signer (the CKS signer)
    - adds PS4KEK.crt as the only signer that may replace the policy
    - is signed with the KEK and written in the single-policy format that the boot manager reads
      from \EFI\Microsoft\Boot\SiPolicy.p7b

  Build with -Audit first and test on a PS4: blocked drivers are only logged
  (Event Viewer > Applications and Services > Microsoft > Windows > CodeIntegrity > Operational).
  Build without -Audit once the log is clean.

.EXAMPLE
  .\New-Ps4SiPolicy.ps1 -KeyDir ..\..\Ps4Pkg\SecureBootKeys -KekPfx E:\keys\PS4KEK.pfx -Audit
#>
[CmdletBinding()]
param(
    # Folder with PS4DrvRoot.crt and PS4KEK.crt (DER), normally Ps4Pkg\SecureBootKeys
    [Parameter(Mandatory)] [string] $KeyDir,
    # PFX with the KEK private key (made offline: see README.md)
    [Parameter(Mandatory)] [string] $KekPfx,
    [string] $OutDir = (Join-Path $PSScriptRoot 'out'),
    [switch] $Audit,
    # Policy version: raise it for every policy you ship (a lower version is not accepted over a higher one)
    [version] $Version = '1.0.0.0'
)
$ErrorActionPreference = 'Stop'
Import-Module ConfigCI

$signtool = Get-ChildItem "${env:ProgramFiles(x86)}\Windows Kits\10\bin\*\x64\signtool.exe" -ErrorAction SilentlyContinue |
    Sort-Object FullName -Descending | Select-Object -First 1
if (-not $signtool) {
    # No Windows SDK: take signtool from Microsoft's own NuGet package Microsoft.Windows.SDK.BuildTools
    $ProgressPreference = 'SilentlyContinue'
    [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
    $feed = 'https://api.nuget.org/v3-flatcontainer/microsoft.windows.sdk.buildtools'
    $ver = ((Invoke-RestMethod "$feed/index.json").versions | Where-Object { $_ -notmatch '-' })[-1]
    $dir = Join-Path $env:TEMP "sdk-buildtools-$ver"
    if (-not (Test-Path $dir)) {
        Write-Host "signtool: downloading Microsoft.Windows.SDK.BuildTools $ver from nuget.org"
        $zip = "$dir.zip"
        Invoke-WebRequest "$feed/$ver/microsoft.windows.sdk.buildtools.$ver.nupkg" -OutFile $zip -UseBasicParsing
        Expand-Archive $zip $dir
        Remove-Item $zip
    }
    $signtool = Get-ChildItem $dir -Recurse -Filter signtool.exe | Where-Object FullName -match '\\x64\\' | Select-Object -First 1
    if (-not $signtool) { throw 'signtool.exe not found' }
    $sig = Get-AuthenticodeSignature $signtool.FullName
    if ($sig.Status -ne 'Valid' -or $sig.SignerCertificate.Subject -notmatch 'O=Microsoft Corporation') {
        throw "signtool.exe from the package is not signed by Microsoft: $($sig.Status)"
    }
}

$root = Join-Path (Resolve-Path $KeyDir) 'PS4DrvRoot.crt'
$kek  = Join-Path (Resolve-Path $KeyDir) 'PS4KEK.crt'
foreach ($f in $root, $kek) { if (-not (Test-Path $f)) { throw "missing $f" } }

New-Item $OutDir -ItemType Directory -Force | Out-Null
$xml = Join-Path $OutDir 'SiPolicy.xml'
$bin = Join-Path $OutDir 'SiPolicy.bin'
$p7b = Join-Path $OutDir 'SiPolicy.p7b'

Copy-Item "$env:windir\schemas\CodeIntegrity\ExamplePolicies\DefaultWindows_Enforced.xml" $xml -Force

# Single-policy format: the boot manager loads SiPolicy.p7b only in this format. ConfigCI takes a
# legacy policy as PolicyTypeID = the legacy GUID with no PolicyID / BasePolicyID (the compiled policy
# then carries both, equal to PolicyTypeID).
$legacy = '{A244370E-44C9-4C06-B551-F6016E563076}'
[xml] $doc = Get-Content $xml
$ns = $doc.SiPolicy.NamespaceURI
$doc.SiPolicy.RemoveAttribute('PolicyType')
foreach ($n in 'PolicyID', 'BasePolicyID') {
    $node = $doc.SiPolicy.SelectSingleNode("*[local-name()='$n']")
    if ($node) { [void] $doc.SiPolicy.RemoveChild($node) }
}
$node = $doc.SiPolicy.SelectSingleNode("*[local-name()='PolicyTypeID']")
if (-not $node) { $node = $doc.SiPolicy.PrependChild($doc.CreateElement('PolicyTypeID', $ns)) }
$node.InnerText = $legacy
$doc.Save($xml)

# Options:  0 UMCI off (applications are not restricted)
#           6 unsigned policy off (this policy is signed)
#          10 boot audit on failure (a blocked boot-critical driver falls back to audit, not a boot loop)
#           3 audit mode, only with -Audit
Set-RuleOption -FilePath $xml -Option 0 -Delete
Set-RuleOption -FilePath $xml -Option 6 -Delete
Set-RuleOption -FilePath $xml -Option 10
if ($Audit) { Set-RuleOption -FilePath $xml -Option 3 } else { Set-RuleOption -FilePath $xml -Option 3 -Delete }

Add-SignerRule -FilePath $xml -CertificatePath $root -Kernel
Add-SignerRule -FilePath $xml -CertificatePath $kek -Update
Set-CIPolicyVersion -FilePath $xml -Version $Version.ToString()

ConvertFrom-CIPolicy -XmlFilePath $xml -BinaryFilePath $bin | Out-Null

# Sign with the KEK.  The PFX goes into the user's store only for the signing, non-exportable,
# so its passphrase is never on a command line.
$pw = Read-Host -AsSecureString "Passphrase for $KekPfx"
$cert = Import-PfxCertificate -FilePath $KekPfx -CertStoreLocation Cert:\CurrentUser\My -Password $pw
try {
    & $signtool.FullName sign /v /sha1 $cert.Thumbprint /s My /fd sha256 `
        /p7 $OutDir /p7co 1.3.6.1.4.1.311.79.1 /p7ce Embedded $bin
    if ($LASTEXITCODE -ne 0) { throw "signtool failed ($LASTEXITCODE)" }
} finally {
    Remove-Item "Cert:\CurrentUser\My\$($cert.Thumbprint)" -DeleteKey -ErrorAction SilentlyContinue
}
Move-Item "$bin.p7" $p7b -Force
Write-Host "Policy: $p7b  (version $Version, $(if ($Audit) { 'audit' } else { 'enforced' }))"
