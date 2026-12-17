<#
.SYNOPSIS
  Turns Custom Kernel Signers (CKS) on for Windows 10 on the PS4 (unofficial), so the CKS-signed drivers
  load with Secure Boot on and without test-signing.

.DESCRIPTION
  Windows 10 has no supported way to enable CKS (Microsoft supports it on Windows 11 24H2 and later only).
  This does what Geoff Chappell's notes, HyperSine/Windows10-CustomKernelSigners and valinet/ssde describe:

    1. (now, as Administrator) registers ps4cks.sys, a CKS-signed boot-start driver that keeps CKS licensed,
       and makes the next boot run this script in setup mode;
    2. (setup mode, as SYSTEM) sets CodeIntegrity-AllowConfigurablePolicy-CustomKernelSigners to 1 in the
       ProductPolicy value (only writable in setup mode), leaves setup mode and reboots.

  At that boot the kernel reads the value, so PS4DrvRoot (trusted by SiPolicy.p7b) signs kernel code,
  ps4cks.sys loads and from then on puts the value back whenever the license service drops it.

  Needs: Secure Boot on with the 42EDK II keys, SiPolicy.p7b installed (cks\Install-Ps4SiPolicy.ps1, then a
  reboot), Windows 10 Pro or above.  Log: %SystemRoot%\Ps4Cks\enable.log.

  -Undo removes ps4cks; CKS then turns off at the second reboot after.
#>
[CmdletBinding()]
param([switch] $SetupMode, [switch] $Undo, [switch] $NoPrompt, [switch] $KeeperOnly)
$ErrorActionPreference = 'Stop'

$Home_ = Join-Path $env:SystemRoot 'Ps4Cks'
$Log = Join-Path $Home_ 'enable.log'
$CksName = 'CodeIntegrity-AllowConfigurablePolicy-CustomKernelSigners'
$Options = 'HKLM:\SYSTEM\CurrentControlSet\Control\ProductOptions'
$Setup = 'HKLM:\SYSTEM\Setup'

function Log([string] $m) {
    $line = "$(Get-Date -Format s)  $m"
    Write-Host $line
    if (Test-Path $Home_) { Add-Content -Path $Log -Value $line }
}

# Offset of the CKS DWORD in a ProductPolicy blob, or -1.  Same checks as ps4cks.c.
function Find-Cks([byte[]] $b) {
    $u32 = { param($o) [BitConverter]::ToUInt32($b, $o) }
    $u16 = { param($o) [BitConverter]::ToUInt16($b, $o) }
    if ($b.Length -lt 24 -or (& $u32 0) -ne $b.Length -or (& $u32 4) + 24 -ne $b.Length) { throw 'ProductPolicy: bad header' }
    $end = $b.Length - 4
    if ((& $u32 $end) -ne 0x45) { throw 'ProductPolicy: no end marker' }
    $p = 20
    while ($p + 16 -le $end) {
        $total = & $u16 $p; $nameLen = & $u16 ($p + 2); $type = & $u16 ($p + 4); $dataLen = & $u16 ($p + 6)
        if ($total -lt 16 -or $p + $total -gt $end -or ($nameLen % 2) -or 16 + $nameLen + $dataLen -gt $total) {
            throw "ProductPolicy: bad entry at $p"
        }
        $name = [Text.Encoding]::Unicode.GetString($b, $p + 16, $nameLen)
        if ($name -eq $CksName) {
            if ($type -ne 4 -or $dataLen -ne 4) { throw "ProductPolicy: $CksName is not a DWORD" }
            return $p + 16 + $nameLen
        }
        $p += $total
    }
    return -1
}

function Leave-SetupMode {
    Set-ItemProperty $Setup -Name SetupType -Value 0 -Type DWord
    Set-ItemProperty $Setup -Name CmdLine -Value '' -Type String
}

if ($SetupMode) {
    # Phase 2: setup mode, SYSTEM.  Whatever happens, leave setup mode, or Windows boots into it again.
    try {
        Log 'setup mode: setting the CKS product policy'
        $b = [byte[]] (Get-ItemProperty $Options -Name ProductPolicy).ProductPolicy
        $o = Find-Cks $b
        if ($o -lt 0) { throw "this edition has no $CksName (Home?)" }
        if ([BitConverter]::ToUInt32($b, $o) -ne 1) {
            [BitConverter]::GetBytes([uint32] 1).CopyTo($b, $o)
            Set-ItemProperty $Options -Name ProductPolicy -Value $b -Type Binary
            Start-Sleep -Seconds 1
            $back = [byte[]] (Get-ItemProperty $Options -Name ProductPolicy).ProductPolicy
            if ([BitConverter]::ToUInt32($back, (Find-Cks $back)) -ne 1) { throw 'the value did not stay (not in setup mode?)' }
        }
        Log 'setup mode: done'
    } catch {
        Log "setup mode: FAILED: $_"
    } finally {
        Leave-SetupMode
        Log 'setup mode: left, rebooting'
    }
    & "$env:SystemRoot\System32\shutdown.exe" /r /t 0
    exit 0
}

# Administrator only from here.
if (-not ([Security.Principal.WindowsPrincipal] [Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator)) { throw 'run as Administrator (enable.cmd asks for it)' }

if ($Undo) {
    & sc.exe stop ps4cks | Out-Null
    & sc.exe delete ps4cks | Out-Null
    Remove-Item (Join-Path $env:SystemRoot 'System32\drivers\ps4cks.sys') -Force -ErrorAction SilentlyContinue
    Write-Host 'ps4cks removed.  CKS turns off by itself within two reboots; CKS-signed drivers then stop loading.'
    exit 0
}

$build = [Environment]::OSVersion.Version.Build
if ($build -ge 22000) {
    Write-Warning "Windows 11 (build $build): use Microsoft's supported CKS setup instead (tools\cks\README.md)."
}
if (-not (Confirm-SecureBootUEFI)) { throw 'Secure Boot is off: turn it on in UEFI Setup (sec.secureboot) first' }

# SiPolicy.p7b on the EFI system partition
$letter = (68..90 | ForEach-Object { [char]$_ } | Where-Object { -not (Test-Path "${_}:\") } | Select-Object -Last 1)
mountvol "${letter}:" /s
if ($LASTEXITCODE -ne 0) { throw 'could not mount the EFI system partition' }
try { $policy = Test-Path "${letter}:\EFI\Microsoft\Boot\SiPolicy.p7b" } finally { mountvol "${letter}:" /d }
if (-not $policy) { throw 'SiPolicy.p7b is not installed: run cks\Install-Ps4SiPolicy.ps1 and reboot first' }

# ps4cks.sys must carry the CKS signature (PS4DrvSign, chained to PS4DrvRoot)
$sys = Join-Path $PSScriptRoot 'ps4cks.sys'
foreach ($c in @(@('PS4DrvRoot.crt', 'Root'), @('PS4DrvSign.crt', 'TrustedPublisher'))) {
    $f = Join-Path $PSScriptRoot $c[0]
    if (-not (Test-Path $f)) { throw "missing $($c[0]) next to this script" }
    # certutil, not Import-Certificate: the cmdlet can fail with "Access is denied" even elevated.  A failed
    # import is not fatal: the trust the kernel uses comes from SiPolicy.p7b, not from these stores.
    $ErrorActionPreference = 'Continue'   # PS 5.1 turns a native command's stderr into errors
    $out = & certutil.exe -f -addstore $c[1] $f 2>&1
    $ErrorActionPreference = 'Stop'
    if ($LASTEXITCODE -ne 0) { Log "enable: certutil -addstore $($c[1]) $($c[0]) failed ($LASTEXITCODE): $out" }
}
# The signer must be PS4DrvSign itself and the file intact; whether Windows' own stores trust the chain
# does not matter here (Valid, or NotTrusted/UnknownError when the root did not go in).
$sig = Get-AuthenticodeSignature $sys
$signer = New-Object Security.Cryptography.X509Certificates.X509Certificate2 (Join-Path $PSScriptRoot 'PS4DrvSign.crt')
if (($sig.Status -notin 'Valid', 'NotTrusted', 'UnknownError') -or ($sig.SignerCertificate -eq $null) -or
    ($sig.SignerCertificate.Thumbprint -ne $signer.Thumbprint)) {
    throw "ps4cks.sys is not CKS-signed ($($sig.Status)): use the CKS release"
}

# A home for this script that only SYSTEM and Administrators can change: setup mode runs it as SYSTEM.
New-Item $Home_ -ItemType Directory -Force | Out-Null
& icacls.exe $Home_ /inheritance:r /grant:r '*S-1-5-18:(OI)(CI)F' '*S-1-5-32-544:(OI)(CI)F' | Out-Null
if ($LASTEXITCODE -ne 0) { throw "icacls failed on $Home_" }
$self = Join-Path $Home_ 'Enable-Ps4Cks.ps1'
Copy-Item $PSCommandPath $self -Force
Log "enable: build $build, Secure Boot on, SiPolicy.p7b present, ps4cks.sys signed by $($sig.SignerCertificate.Subject)"

# The keeper: boot start (only drivers the boot loader loads see the setup-mode value), errors ignored so a
# boot where CKS is off still comes up.
Copy-Item $sys (Join-Path $env:SystemRoot 'System32\drivers\ps4cks.sys') -Force
& sc.exe query ps4cks *> $null
if ($LASTEXITCODE -eq 0) { & sc.exe delete ps4cks | Out-Null }
& sc.exe create ps4cks type= kernel start= boot error= ignore binPath= 'System32\drivers\ps4cks.sys' DisplayName= 'PS4 CKS keeper' | Out-Null
if ($LASTEXITCODE -ne 0) { throw 'sc create ps4cks failed' }
Log 'enable: ps4cks registered (boot start)'

# The value the running kernel uses (the registry copy can differ until the next start)
Add-Type -Namespace Ps4Cks -Name Slc -MemberDefinition @'
[DllImport("slc.dll", CharSet = CharSet.Unicode)]
public static extern int SLGetWindowsInformationDWORD(string name, out int value);
'@
$live = 0
$liveOk = [Ps4Cks.Slc]::SLGetWindowsInformationDWORD($CksName, [ref] $live) -eq 0
$armed = [int] (Get-ItemProperty $Setup -Name SetupType -ErrorAction SilentlyContinue).SetupType -ne 0

if ($KeeperOnly -or ($liveOk -and $live -eq 1)) {
    # CKS is on already: setup mode is not needed, and starting in it again with CKS on is what kept Windows from
    # starting.  Only the keeper; clear a setup mode left armed by an earlier run.
    if ($armed) { Leave-SetupMode; Log 'enable: cleared a setup mode left armed' }
    Log "enable: CKS is $(if ($liveOk) { $live } else { 'unknown' }): keeper only, setup mode not armed"
    Write-Host 'ps4cks is installed; restart once so it starts.'
    exit 0
}
if ($armed) {
    Log 'enable: setup mode is armed already: restart to let it finish, nothing armed twice'
    Write-Host 'Setup mode is already armed: restart Windows to finish turning CKS on.'
    exit 0
}

# Next boot: setup mode runs phase 2
$cmd = "$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe -NoProfile -ExecutionPolicy Bypass -File `"$self`" -SetupMode"
Set-ItemProperty $Setup -Name CmdLine -Value $cmd -Type String
Set-ItemProperty $Setup -Name SetupType -Value 1 -Type DWord
Log 'enable: setup mode armed for the next boot'

Write-Host ''
Write-Host 'Reboot now.  Windows starts in setup mode (a black screen for a moment), sets the value and reboots again.'
Write-Host "Afterwards check it with cks\Check-Ps4Cks.ps1.  Log: $Log"
# -NoPrompt (the dashboard): no question; the caller restarts when the user says so
if (-not $NoPrompt -and (Read-Host 'Reboot now? [y/N]') -match '^[yY]') { Restart-Computer -Force }
