<#
.SYNOPSIS
  Puts SiPolicy.p7b on the PS4's EFI system partition (CKS release).  Run as Administrator on the PS4.
#>
[CmdletBinding()]
param([string] $Policy)
$ErrorActionPreference = 'Stop'
# $PSScriptRoot is empty in a param default under powershell -File on 5.1
if (-not $Policy) { $Policy = Join-Path (Split-Path -Parent $MyInvocation.MyCommand.Path) 'SiPolicy.p7b' }

if (-not (Test-Path $Policy)) { throw "missing $Policy" }
if (-not (Confirm-SecureBootUEFI)) {
    throw 'Secure Boot is off: turn sec.secureboot on in UEFI Setup first (custom kernel signers need it)'
}

$letter = (68..90 | ForEach-Object { [char]$_ } | Where-Object { -not (Test-Path "${_}:\") } | Select-Object -Last 1)
mountvol "${letter}:" /s
if ($LASTEXITCODE -ne 0) { throw 'could not mount the EFI system partition' }
$same = $false
try {
    $dest = "${letter}:\EFI\Microsoft\Boot\SiPolicy.p7b"
    if ((Test-Path $dest) -and (Get-FileHash $dest).Hash -eq (Get-FileHash $Policy).Hash) {
        # nothing to change: no copy, no backup over the working one, no restart
        $same = $true
        Write-Host "$dest is this policy already."
    } else {
        if (Test-Path $dest) { Copy-Item $dest "$dest.bak" -Force }
        Copy-Item $Policy $dest -Force
        Write-Host "Installed $dest.  Reboot to apply."
        Write-Host 'If Windows does not start: in the recovery Command Prompt run cks\Recover-Ps4Cks.cmd from the USB stick.'
    }
} finally {
    mountvol "${letter}:" /d
}
# 10: already installed (the dashboard then asks for no restart)
if ($same) { exit 10 }
exit 0
