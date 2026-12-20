# Read-only Windows PnP/NDIS diagnostics for Baikal MTS M0/M1.
[CmdletBinding()]
param(
    [ValidateRange(1,168)][int]$Hours = 24,
    [string]$OutFile,
    [switch]$SelfTest
)
$ErrorActionPreference = 'Stop'
# Windows PowerShell 5.1 can leave PSScriptRoot empty in a param initializer.
if (-not $OutFile) {
    $OutFile = Join-Path (Split-Path -Parent $MyInvocation.MyCommand.Path) 'mts-probe.txt'
}
$Fields = @{
    1 = @('BAR0')
    2 = @('MapStatus')
    3 = @('MAC04','MAC08','Filter10','TX34','RX38','Mask54')
    4 = @('BAR0','ResourceCount')
    5 = @('Index','StartLow','StartHigh','Length','Flags')
    6 = @('TXCurrent3C','RXCurrent40','TXBase44','RXBase48','IRQ50','Clock7C')
    7 = @('ReadValidMask','BAR0','PCICommandStatus','PCIClassRevision','ResourceCount')
    8 = @('MAC14','MAC18','BaselineIssues')
    9 = @('BAR0Low','BAR0High','DecodedLow','DecodedHigh','DecodeValid')
    10 = @('ConfigStatus','VendorDevice','PCICommandStatus','GlueBAR2','GlueBAR3','Bus','DeviceFunction')
    11 = @('Reason','Status','RawCount','TranslatedCount','GateAddressLow','GateAddressHigh','GateValue')
    12 = @('GlueStartStatus')
    13 = @('SMI00','Control0C','Config30','Config74','Control78','ErrorControl9C','ConfigAC')
}
function Read-HexLE32([string]$Hex, [int]$At) {
    [Convert]::ToUInt32(($Hex.Substring($At+6,2) + $Hex.Substring($At+4,2) +
        $Hex.Substring($At+2,2) + $Hex.Substring($At,2)),16)
}
function Get-MtsRecord([string]$Hex) {
    $Hex = $Hex -replace '\s',''
    if ($Hex -notmatch '^(?:[0-9a-fA-F]{2})+$') { return }
    for ($i=0; $i+16 -le $Hex.Length; $i+=2) {
        if ($Hex.Substring($i,8) -ine '3053544D') { continue }
        $stage = Read-HexLE32 $Hex ($i+8)
        if ($stage -lt 1 -or $stage -gt 13) { continue }
        $stage = [int]$stage
        $names = $Fields[$stage]
        if ($i+16+8*$names.Count -gt $Hex.Length) { continue }
        $values = [ordered]@{}
        for ($j=0; $j -lt $names.Count; ++$j) {
            $values[$names[$j]] = Read-HexLE32 $Hex ($i+16+8*$j)
        }
        [pscustomobject]@{ Stage=$stage; Values=$values }
        $i += 14+8*$names.Count
    }
}
function Format-MtsRecord($Record) {
    'MTS stage {0}:' -f $Record.Stage
    foreach ($key in $Record.Values.Keys) {
        '  {0} = 0x{1:X8}' -f $key,$Record.Values[$key]
    }
    if ($Record.Stage -eq 3) {
        $v = $Record.Values.MAC04
        if ($v -ne [uint32]::MaxValue) {
            $speed = @('10','100','1000','reserved/unknown')[($v -shr 2) -band 3]
            '  MAC link={0}, speed field={1} Mbps, full duplex={2} (not an NDIS link indication)' -f (($v -band 1) -ne 0),$speed,(($v -band 16) -ne 0)
        } else { '  MAC read returned all ones; link decode unavailable.' }
    }
    if ($Record.Stage -eq 11) {
        $why = $Record.Values.Reason
        $reasonNames = @('read succeeded','PCI config read failed','identity/location/memory decode mismatch',
                         'BAR2 decode mismatch','assigned resource mismatch','map failed','all-ones gate read')
        if ($why -lt $reasonNames.Count) { '  Glue result: {0}' -f $reasonNames[$why] }
        if ($why -eq 0) {
            '  Ethernet gate zero={0}; read-only sample is NOT an ownership/lifetime guarantee for DMA.' -f ($Record.Values.GateValue -eq 0)
        }
    }
    if ($Record.Stage -eq 8) {
        $issues = $Record.Values.BaselineIssues
        if ($issues -eq 0) { '  Matches the Linux MAC/ring-control comparison, NOT proof of safe DMA or glue ownership.' }
        if ($issues -band 1) { '  Issue 0x01: an all-ones register read' }
        if ($issues -band 2) { '  Issue 0x02: nonzero inherited TX/RX control' }
        if ($issues -band 4) { '  Issue 0x04: MAC config/status/filter differs from Linux baseline' }
        if ($issues -band 8) { '  Issue 0x08: unfamiliar interrupt mask' }
        if ($issues -band 16) { '  Issue 0x10: zero or multicast inherited MAC' }
    }
}
if ($SelfTest) {
    $r = @(Get-MtsRecord '000000003053544D03000000180B0000007C590F85000000000000000000000018100000')
    if ($r.Count -ne 1 -or $r[0].Stage -ne 3 -or $r[0].Values.MAC04 -ne 0xb18 -or $r[0].Values.Mask54 -ne 0x1018) { throw 'stage 3 decode failed' }
    $r = @(Get-MtsRecord '3053544D08000000010200000504030210000000')
    if ($r.Count -ne 1 -or $r[0].Values.BaselineIssues -ne 16) { throw 'stage 8 decode failed' }
    if (@(Get-MtsRecord '3053544D03000000').Count -ne 0) { throw 'truncated record accepted' }
    if (@(Get-MtsRecord '3053544D0E00000000000000').Count -ne 0) { throw 'unknown stage accepted' }
    $r = @(Get-MtsRecord '3053544D09000000040000C200000000000000C20000000001000000')
    if ($r.Count -ne 1 -or $r[0].Stage -ne 9 -or $r[0].Values.BAR0Low -ne 3254779908 -or $r[0].Values.DecodeValid -ne 1) { throw 'stage 9 decode failed' }
    $r = @(Get-MtsRecord '3053544D0B00000000000000000000000300000003000000500491C80000000000000000')
    if ($r.Count -ne 1 -or $r[0].Stage -ne 11 -or $r[0].Values.RawCount -ne 3 -or $r[0].Values.GateValue -ne 0) { throw 'stage 11 decode failed' }
    $r = @(Get-MtsRecord '3053544D0D00000001000000020000000300000004000000050000000600000007000000')
    if ($r.Count -ne 1 -or $r[0].Stage -ne 13 -or $r[0].Values.ConfigAC -ne 7) { throw 'stage 13 decode failed' }
    'MTS collector decode tests: 7 passed'
    return
}
& {
    'BAIKAL MTS hardware probe report'
    'Collected: {0:o}' -f (Get-Date)
    'Window: last {0} hours (includes older probe attempts within this window)' -f $Hours
    ''
    '--- Present GBE and glue PCI functions ---'
    try {
        $devs = @(Get-PnpDevice -PresentOnly | Where-Object {
            $_.InstanceId -match '^PCI\\VEN_104D&DEV_(90D8|90DB)(&|\\)'
        })
        if ($devs.Count -eq 0) { 'No matching present PCI devices.' }
        foreach ($d in $devs) {
            $d | Format-List Status,Class,FriendlyName,InstanceId,Problem | Out-String
            Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName @(
                'DEVPKEY_Device_LocationInfo','DEVPKEY_Device_LocationPaths',
                'DEVPKEY_Device_Service','DEVPKEY_Device_ProblemCode',
                'DEVPKEY_Device_ProblemStatus','DEVPKEY_Device_DriverInfPath',
                'DEVPKEY_Device_DriverVersion','DEVPKEY_Device_DevNodeStatus'
            ) -ErrorAction SilentlyContinue | Format-List KeyName,Data | Out-String
            # PnPUtil only queries OS-owned resources and the installed stack.
            & pnputil.exe /enum-devices /instanceid $d.InstanceId /resources /services /stack |
                Out-String -Width 240
        }
    } catch { 'PnP query failed: ' + $_.Exception.Message }
    ''
    '--- NDIS diagnostic events ---'
    $found = 0
    try {
        $events = Get-WinEvent -FilterHashtable @{
            LogName='System'; StartTime=(Get-Date).AddHours(-$Hours)
        } -MaxEvents 8000 -ErrorAction SilentlyContinue
        foreach ($event in $events) {
            $raw = $event.ToXml()
            if ($raw -notmatch '3053544D') { continue }
            $xml = [xml]$raw
            $records = @()
            foreach ($node in $xml.SelectNodes("//*[local-name()='Binary' or local-name()='Data']")) {
                $records += @(Get-MtsRecord $node.InnerText)
            }
            $found++
            'Event RecordId={0} Time={1:o} Provider={2} ID={3}' -f $event.RecordId,$event.TimeCreated,$event.ProviderName,$event.Id
            foreach ($record in $records) { Format-MtsRecord $record }
            if ($records.Count -eq 0) { 'Marker found but payload not decoded; inspect XML.' }
            $raw
        }
    } catch { 'Event query failed: ' + $_.Exception.Message }
    if ($found -eq 0) { 'No MTS marker found. Check that the intended INF version installed and the driver actually attempted to start.' }
    ''
    'Note: this collector itself only reads PnP and System event data. A separately installed glue diagnostic driver performs the bounded gate read during PnP start.'
} | Out-String -Width 240 | Tee-Object -FilePath $OutFile
"Saved $OutFile"
