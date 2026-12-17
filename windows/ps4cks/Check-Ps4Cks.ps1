# Shows whether Custom Kernel Signers is on: Secure Boot, the CKS license value, the kernel's view
# (CI\Protected\Licensed) and the ps4cks keeper service.
Add-Type -Namespace Ps4 -Name Slc -MemberDefinition '[DllImport("slc.dll",CharSet=CharSet.Unicode)] public static extern int SLGetWindowsInformationDWORD(string n, out int v);'
$v = -1; [void] [Ps4.Slc]::SLGetWindowsInformationDWORD('CodeIntegrity-AllowConfigurablePolicy-CustomKernelSigners', [ref] $v)
$lic = (Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control\CI\Protected' -Name Licensed -ErrorAction SilentlyContinue).Licensed
$svc = Get-CimInstance Win32_SystemDriver -Filter "Name='ps4cks'" -ErrorAction SilentlyContinue
[pscustomobject]@{
    SecureBoot          = try { Confirm-SecureBootUEFI } catch { 'unknown' }
    CksLicenseValue     = $v
    KernelLicensed      = $lic
    Ps4CksState         = if ($svc) { "$($svc.State) ($($svc.StartMode))" } else { 'not installed' }
} | Format-List
if ($v -eq 1 -and $lic -eq 1 -and $svc.State -eq 'Running') { Write-Host 'CKS is on: install the drivers with their install.cmd.' -ForegroundColor Green }
else { Write-Host 'CKS is not fully on yet (see enable.log in %SystemRoot%\Ps4Cks).' -ForegroundColor Yellow }
