# Install ps4sdio on the PS4's Windows (run as Administrator, in this folder).
# Test-signing release: needs bcdedit /set testsigning on (then reboot). CKS release: needs neither.
# Everything is logged to install.log next to this script.
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot
Start-Transcript -Path (Join-Path $PSScriptRoot 'install.log') -Force | Out-Null
try {
    # The CKS release comes signed (tools/cks/Sign-Ps4Drivers.ps1): its catalog is next to this script.
    $presigned = Test-Path .\ps4sdio.cat
    if ($presigned) {
        # CKS package: trust its issuer (PS4DrvRoot) and its signer (PS4DrvSign), shipped next to this script
        foreach ($c in @(@('PS4DrvRoot.crt', 'Root'), @('PS4DrvSign.crt', 'TrustedPublisher'))) {
            if (-not (Test-Path ".\$($c[0])")) { throw "missing $($c[0]) next to install.ps1" }
            # certutil: Import-Certificate can fail with "Access is denied" even elevated
            $eap = $ErrorActionPreference; $ErrorActionPreference = 'Continue'
            $out = & certutil.exe -f -addstore $c[1] ".\$($c[0])" 2>&1
            $ErrorActionPreference = $eap
            if ($LASTEXITCODE -ne 0) { throw "certutil -addstore $($c[1]) $($c[0]) failed: $out" }
        }
    }
    if (-not $presigned) {
        $subject = 'CN=PS4 UEFI Test'
        $cert = Get-ChildItem Cert:\LocalMachine\My | Where-Object Subject -eq $subject | Select-Object -First 1
        if (-not $cert) {
            $cert = New-SelfSignedCertificate -Subject $subject -Type CodeSigningCert `
                -CertStoreLocation Cert:\LocalMachine\My -KeyExportPolicy NonExportable `
                -HashAlgorithm SHA256 -NotAfter (Get-Date).AddYears(10)
            foreach ($store in 'Root', 'TrustedPublisher') {
                $s = New-Object System.Security.Cryptography.X509Certificates.X509Store($store, 'LocalMachine')
                $s.Open('ReadWrite'); $s.Add($cert); $s.Close()
            }
        }
    }

    # work on a copy on C: (the stick stays untouched)
    $pkg = Join-Path $env:TEMP ('ps4sdio-pkg-' + [guid]::NewGuid())   # a fresh name: nothing planted in advance
    Remove-Item $pkg -Recurse -Force -ErrorAction SilentlyContinue
    New-Item $pkg -ItemType Directory | Out-Null
    Copy-Item .\ps4sdio.sys, .\ps4sdio.inf $pkg

    # Wi-Fi/BT module firmware (Marvell, linux-firmware mrvl/sd8897_uapsta.bin), loaded by the driver
    # from System32\drivers.  The release zip has it next to this script.
    if (Test-Path .\sd8897_uapsta.bin) {
        Copy-Item .\sd8897_uapsta.bin (Join-Path $env:SystemRoot 'System32\drivers\sd8897_uapsta.bin') -Force
    } elseif (-not (Test-Path (Join-Path $env:SystemRoot 'System32\drivers\sd8897_uapsta.bin'))) {
        Write-Warning 'sd8897_uapsta.bin not found: Wi-Fi/Bluetooth will not start until it is in System32\drivers'
    }

    # Keep existing packages available for rollback, including on a no-op reinstall.
    if ($presigned) {
        Copy-Item .\ps4sdio.cat $pkg
    } else {
        Set-AuthenticodeSignature -FilePath "$pkg\ps4sdio.sys" -Certificate $cert -HashAlgorithm SHA256
        New-FileCatalog -Path $pkg -CatalogFilePath "$pkg\ps4sdio.cat" -CatalogVersion 2.0 | Out-Null
        Set-AuthenticodeSignature -FilePath "$pkg\ps4sdio.cat" -Certificate $cert -HashAlgorithm SHA256
    }

    pnputil /add-driver "$pkg\ps4sdio.inf" /install
    Write-Host "pnputil exit code $LASTEXITCODE"
    $result = $LASTEXITCODE
    if ($result -eq 259) {
        Write-Warning 'No replacement installed. Check device status below and the active INF in Device Manager.'
    }
    Get-CimInstance Win32_PnPEntity -Filter "Service='ps4sdio'" -ErrorAction Continue |
        Select-Object Name, Status, ConfigManagerErrorCode | Format-Table -AutoSize | Out-Host
    if ($result -ne 0 -and $result -ne 259) {
        # the reason is only in the SetupAPI log
        Write-Host "---- setupapi.dev.log (tail) ----"
        Get-Content "$env:windir\INF\setupapi.dev.log" -Tail 80 | ForEach-Object { Write-Host $_ }
    }
} catch {
    Write-Host "FAILED: $_"
    Write-Host $_.ScriptStackTrace
} finally {
    Stop-Transcript | Out-Null
}
