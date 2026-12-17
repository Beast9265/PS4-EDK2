# Read-only diagnostics. Run from the extracted CKS ps4sdio directory.
$ErrorActionPreference = 'Continue'
Get-CimInstance Win32_OperatingSystem | Select-Object Caption, BuildNumber
Get-CimInstance Win32_PnPEntity | Where-Object {
    $_.Service -eq 'ps4sdio' -or $_.DeviceID -like 'PCI\VEN_104D&DEV_90CB*'
} | ForEach-Object {
    $dev = $_
    $binding = Get-CimInstance Win32_PnPSignedDriver | Where-Object DeviceID -eq $dev.DeviceID
    [pscustomobject]@{ Device=$dev.Name; Code=$dev.ConfigManagerErrorCode; INF=$binding.InfName; Version=$binding.DriverVersion; Signer=$binding.Signer }
} | Format-List
$service = Get-CimInstance Win32_SystemDriver -Filter "Name='ps4sdio'"
$active = ([string]$service.PathName).Trim('"') -replace '^\\\\\?\\','' -replace '^\\\?\?\\','' -replace '^\\SystemRoot\\',"$env:windir\"
foreach ($path in '.\ps4sdio.sys','.\ps4sdio.cat',$active) {
    if (!$path) { continue }
    if (Test-Path -LiteralPath $path) {
        $sig = Get-AuthenticodeSignature -LiteralPath $path
        [pscustomobject]@{File=$path; SHA256=(Get-FileHash $path).Hash; Status=$sig.Status; Signer=$sig.SignerCertificate.Subject} | Format-List
    }
}
Get-WinEvent -LogName 'Microsoft-Windows-CodeIntegrity/Operational' -MaxEvents 1000 |
    Where-Object { $_.Message -match 'ps4sdio' } |
    Select-Object -First 5 TimeCreated,Id,Message | Format-List
