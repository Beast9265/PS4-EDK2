# Install the NDIS frontend after arming ps4mtsnet on the PS4 test Windows (Administrator).
# Test-signing release: needs bcdedit /set testsigning on (then reboot). CKS release: needs neither.
# Everything is logged to install.log next to this script.
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot
Start-Transcript -Path (Join-Path $PSScriptRoot 'install.log') -Force | Out-Null
try {
    # The CKS release comes signed (tools/cks/Sign-Ps4Drivers.ps1): its catalog is next to this script.
    $presigned = Test-Path .\ps4mtsnet.cat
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
    $pkg = Join-Path $env:TEMP ('ps4mtsnet-pkg-' + [guid]::NewGuid())   # a fresh name: nothing planted in advance
    Remove-Item $pkg -Recurse -Force -ErrorAction SilentlyContinue
    New-Item $pkg -ItemType Directory | Out-Null
    Copy-Item .\ps4mtsnet.sys, .\ps4mtsnet.inf $pkg

    # Keep existing packages available for rollback, including on a no-op reinstall.
    if ($presigned) {
        Copy-Item .\ps4mtsnet.cat $pkg
    } else {
        Set-AuthenticodeSignature -FilePath "$pkg\ps4mtsnet.sys" -Certificate $cert -HashAlgorithm SHA256
        New-FileCatalog -Path $pkg -CatalogFilePath "$pkg\ps4mtsnet.cat" -CatalogVersion 2.0 | Out-Null
        Set-AuthenticodeSignature -FilePath "$pkg\ps4mtsnet.cat" -Certificate $cert -HashAlgorithm SHA256
    }

    # Stage the signed package first. A root enumerated miniport needs a
    # devnode, which pnputil /add-driver alone cannot create.
    & pnputil.exe /add-driver "$pkg\ps4mtsnet.inf"
    if ($LASTEXITCODE -ne 0) { throw "Driver staging failed ($LASTEXITCODE)" }
    $roots = @(Get-PnpDevice -PresentOnly | Where-Object InstanceId -like 'ROOT\*' | Where-Object {
        $ids = (Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName DEVPKEY_Device_HardwareIds -ErrorAction SilentlyContinue).Data
        $ids -contains 'ROOT\PS4MTSNET'
    })
    if ($roots.Count -gt 1) { throw 'Multiple MTS frontend devices; do not create another' }
    if ($roots.Count -eq 0) {
        if (-not ('MtsRootDevice' -as [type])) {
            Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
public static class MtsRootDevice {
    [StructLayout(LayoutKind.Sequential)]
    struct SP_DEVINFO_DATA {
        public uint cbSize;
        public Guid ClassGuid;
        public uint DevInst;
        public IntPtr Reserved;
    }
    [DllImport("setupapi.dll",SetLastError=true)]
    static extern IntPtr SetupDiCreateDeviceInfoList(ref Guid classGuid,IntPtr hwnd);
    [DllImport("setupapi.dll",SetLastError=true,CharSet=CharSet.Unicode)]
    static extern bool SetupDiCreateDeviceInfo(IntPtr set,string name,ref Guid cls,string desc,IntPtr hwnd,uint flags,ref SP_DEVINFO_DATA data);
    [DllImport("setupapi.dll",SetLastError=true,CharSet=CharSet.Unicode)]
    static extern bool SetupDiSetDeviceRegistryProperty(IntPtr set,ref SP_DEVINFO_DATA data,uint prop,byte[] buf,uint size);
    [DllImport("setupapi.dll",SetLastError=true)]
    static extern bool SetupDiCallClassInstaller(uint function,IntPtr set,ref SP_DEVINFO_DATA data);
    [DllImport("setupapi.dll",SetLastError=true)]
    static extern bool SetupDiDestroyDeviceInfoList(IntPtr set);
    public static void Create() {
        Guid net=new Guid("4d36e972-e325-11ce-bfc1-08002be10318");
        IntPtr set=SetupDiCreateDeviceInfoList(ref net,IntPtr.Zero);
        if(set==new IntPtr(-1)) throw new Win32Exception(Marshal.GetLastWin32Error());
        try {
            SP_DEVINFO_DATA d=new SP_DEVINFO_DATA();
            d.cbSize=(uint)Marshal.SizeOf(typeof(SP_DEVINFO_DATA));
            if(!SetupDiCreateDeviceInfo(set,"PS4MTSNET",ref net,"PS4 Baikal MTS Ethernet",IntPtr.Zero,1,ref d))
                throw new Win32Exception(Marshal.GetLastWin32Error());
            byte[] id=System.Text.Encoding.Unicode.GetBytes("ROOT\\PS4MTSNET\0\0");
            if(!SetupDiSetDeviceRegistryProperty(set,ref d,1,id,(uint)id.Length))
                throw new Win32Exception(Marshal.GetLastWin32Error());
            if(!SetupDiCallClassInstaller(0x19,set,ref d)) // DIF_REGISTERDEVICE
                throw new Win32Exception(Marshal.GetLastWin32Error());
        } finally { SetupDiDestroyDeviceInfoList(set); }
    }
}
'@
        }
        [MtsRootDevice]::Create()
    }
    pnputil /add-driver "$pkg\ps4mtsnet.inf" /install
    Write-Host "pnputil exit code $LASTEXITCODE"
    if ($LASTEXITCODE -ne 0) {
        # the reason is only in the SetupAPI log
        Write-Host "---- setupapi.dev.log (tail) ----"
        Get-Content "$env:windir\INF\setupapi.dev.log" -Tail 80 | ForEach-Object { Write-Host $_ }
        throw "NDIS frontend installation failed"
    }
    $front = @(Get-PnpDevice -PresentOnly | Where-Object InstanceId -like 'ROOT\*' | Where-Object {
        (Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName DEVPKEY_Device_HardwareIds -ErrorAction SilentlyContinue).Data -contains 'ROOT\PS4MTSNET'
    })
    if ($front.Count -eq 1 -and $front[0].Status -ne 'OK') {
        & pnputil.exe /restart-device "$($front[0].InstanceId)"
    }
    Get-NetAdapter -IncludeHidden | Where-Object InterfaceDescription -like '*PS4 Baikal MTS Ethernet*' | Format-List Name,InterfaceDescription,Status,LinkSpeed,MacAddress
} catch {
    Write-Host "FAILED: $_"
    Write-Host $_.ScriptStackTrace
    throw
} finally {
    Stop-Transcript | Out-Null
}

