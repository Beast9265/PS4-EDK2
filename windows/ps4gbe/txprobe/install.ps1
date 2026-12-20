# Install unarmed ps4mtstxprobe on the PS4 test Windows (Administrator).
# Test-signing release: needs bcdedit /set testsigning on (then reboot). CKS release: needs neither.
# Everything is logged to install.log next to this script.
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot
Start-Transcript -Path (Join-Path $PSScriptRoot 'install.log') -Force | Out-Null
try {
    # The CKS release comes signed (tools/cks/Sign-Ps4Drivers.ps1): its catalog is next to this script.
    $presigned = Test-Path .\ps4mtstxprobe.cat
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
    $pkg = Join-Path $env:TEMP ('ps4mtstxprobe-pkg-' + [guid]::NewGuid())   # a fresh name: nothing planted in advance
    Remove-Item $pkg -Recurse -Force -ErrorAction SilentlyContinue
    New-Item $pkg -ItemType Directory | Out-Null
    Copy-Item .\ps4mtstxprobe.sys, .\ps4mtstxprobe.inf $pkg

    # Keep existing packages available for rollback, including on a no-op reinstall.
    if ($presigned) {
        Copy-Item .\ps4mtstxprobe.cat $pkg
    } else {
        Set-AuthenticodeSignature -FilePath "$pkg\ps4mtstxprobe.sys" -Certificate $cert -HashAlgorithm SHA256
        New-FileCatalog -Path $pkg -CatalogFilePath "$pkg\ps4mtstxprobe.cat" -CatalogVersion 2.0 | Out-Null
        Set-AuthenticodeSignature -FilePath "$pkg\ps4mtstxprobe.cat" -Certificate $cert -HashAlgorithm SHA256
    }

    pnputil /add-driver "$pkg\ps4mtstxprobe.inf" /install
    Write-Host "pnputil exit code $LASTEXITCODE"
    if ($LASTEXITCODE -ne 0) {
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
