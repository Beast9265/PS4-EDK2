# Read-only Windows PnP/NDIS diagnostics for Baikal MTS M0-M9.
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
    14 = @('Reason','Step','PHYID2','PHYID3','Page','BMCR','LastSMI')
    15 = @('Reason','Step','MMD30_0147','BMSRFirst','BMSRSecond','MAC04After','LastSMI')
    16 = @('Reason','Step','MmdBefore','MmdAfter','WriteAttempted','MAC04After','WaitCount')
    17 = @('Reason','BMSRFirst','BMSRSecond','LastSMI','TX34','RX38','MAC04After')
    18 = @('Reason','RegisterStatus','SGListBytes','DmaAlignment','Allocated','Freed','RawTotalBytes')
    19 = @('Extent','Reason','RawLow','RawHigh','RawLength','AlignedLow','UsableLength')
    20 = @('Reason','TXBaseBefore','RXBaseBefore','TXBaseAfter','RXBaseAfter','TX34','RX38')
    21 = @('Reason','TXVerified','RXVerified','ZeroBytesVerified','TXRing','RXRing','RXPool')
    22 = @('Reason','CapabilityCount','PCIeOffset','PCIeHeader','DeviceCapabilities','DeviceControlStatus','InterruptFlags')
    23 = @('QueryStatus','InterfaceSize','InterfaceVersion','SupportedResetTypes','HasResetCallback','ReferenceReleased','Reserved')
    24 = @('InitializeStatus','MDLs','NBLs','NdisBuffersVerified','DmaRetained','NblPool','DmaPublished')
    25 = @('Action','Paused','Halting','DmaPublished','Reserved1','Reserved2','Reserved3')
    26 = @('MDLsFreed','NBLsFreed','DmaBuffersFreed','DmaDeregistered','DmaPublished','Reserved1','Reserved2')
    27 = @('InterfaceStatus','InterfaceEnabled','Generation','GateMapped')
    28 = @('QueryStatus','InterfaceCount','Version','VendorDevice','GateValue','Generation','Flags')
    29 = @('Reason','TXSubmitted','TXRetired','RXAccepted','RXDropped','FullRingRefused','Reverified')
    30 = @('Reason','TX34','RX38','MaskBefore','MaskAfter','TXPointerStable','RXPointerStable')
    31 = @('Reason','TXOriginal','RXOriginal','TXRebased','RXRebased','TXRestored','RXRestored')
    32 = @('Phase','Reason','PCIeOffset','Samples','PendingSamples','FirstControlStatus','LastControlStatus')
    33 = @('ArmStatus','Armed','ReachedState','BarStatus','GateStatus','PCICommand','Link')
    34 = @('Reason','Published','Completed','Polls','TXCurrent','Word0','Word2')
    35 = @('StopReason','TXControl','RXControl','PendingSamples','StableSamples','Mask','Retained')
    36 = @('GuardStatus','Word1','Word3','IdleEntries','FrameIntact','RawGuard','Retained')
    37 = @('Reason','RingBus','FrameBus','RawBytes','PCICommand','Link','GateStatus')
    38 = @('Reason','RingBus','PoolBus','RawBytes','PCICommand','Link','GateStatus')
    39 = @('Reason','Published','Seen','Good','Dropped','Matched','MatchLength')
    40 = @('StopReason','TXControl','RXControl','PendingSamples','StableSamples','Mask','Retained')
    41 = @('GuardStatus','Addresses','RingPadding','CPUOwned','RawGuard','MatchWord0','Retained')
    42 = @('ArmStatus','Armed','ReachedState','BarStatus','GateStatus','PCICommand','Link')
    43 = @('Reason','PHYID2','PHYID3','Page','BMCR','MmdBefore','MmdAfter')
    44 = @('ReachedState','Published','TXRing','RXRing','Link','Status','GateStatus')
    45 = @('Fault','Active','TXSubmitted','TXCompleted','RXGood','RXDropped','Link')
    46 = @('Fault','Active','TXSubmitted','TXCompleted','RXGood','RXDropped','Link')
    47 = @('InitializeStatus')
    48 = @('State','TXControl','RXControl','TXCursor','RXCursor','Mask','Link')
    49 = @('Exchanges','TXBatches','RXBatches','TXHighWater','RXHighWater','RXBudgetHits','EmptyPolls')
    50 = @('Reason','TXOutstandingBefore','TXOutstandingAfter','TXControl','RXControl','PendingSamples','StableSamples')
    51 = @('GuardStatus','TXIdle','RXAddresses','RingPadding','RawGuard','Retained','Mask')
    52 = @('Reason','TXCursor','RXCursor','TXBase','RXBase','TXSubmitted','TXCompleted')
    53 = @('StopStatus')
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
        if ($stage -lt 1 -or $stage -gt 53) { continue }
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
    if ($Record.Stage -eq 44) {
        '  M7/M8/M9 hardware owner: state={0}, published={1}, ready={2}' -f $Record.Values.ReachedState,$Record.Values.Published,($Record.Values.ReachedState -eq 9)
    }
    if ($Record.Stage -eq 45 -or $Record.Stage -eq 46) {
        '  Native datapath: fault={0}, active={1}, submitted={2}, completed={3}, RX good={4}, dropped={5}' -f $Record.Values.Fault,$Record.Values.Active,$Record.Values.TXSubmitted,$Record.Values.TXCompleted,$Record.Values.RXGood,$Record.Values.RXDropped
    }
    if ($Record.Stage -eq 49) {
        '  M8 batching: exchanges={0}, TX batches={1}, RX batches={2}, TX high water={3}, RX max batch={4}, RX full-budget={5}, empty={6}' -f $Record.Values.Exchanges,$Record.Values.TXBatches,$Record.Values.RXBatches,$Record.Values.TXHighWater,$Record.Values.RXHighWater,$Record.Values.RXBudgetHits,$Record.Values.EmptyPolls
    }
    if ($Record.Stage -eq 50) {
        '  M9 measured stop: reason={0}, outstanding before={1}, after={2}, pending={3}, stable={4}/8' -f $Record.Values.Reason,$Record.Values.TXOutstandingBefore,$Record.Values.TXOutstandingAfter,$Record.Values.PendingSamples,$Record.Values.StableSamples
    }
    if ($Record.Stage -eq 51) {
        '  M9 retained-buffer checks: result={0}, TX idle={1}/256, RX addresses={2}/256, padding={3}, raw={4}, retained={5}' -f $Record.Values.GuardStatus,$Record.Values.TXIdle,$Record.Values.RXAddresses,$Record.Values.RingPadding,$Record.Values.RawGuard,$Record.Values.Retained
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
    if ($Record.Stage -ge 14 -and $Record.Stage -le 17) {
        $why = $Record.Values.Reason
        $reasons = @('reads completed','hardware baseline rejected','not PASSIVE_LEVEL',
                     'SMI all ones','SMI busy before command','SMI W1C clear failed',
                     'SMI completion timeout','SMI completion still busy','MMD reread failed',
                     'unexpected PHY ID','unexpected PHY page/BMCR','command not allowlisted',
                     'unexpected MMD value, no data write','MMD readback not zero','invalid BMSR')
        if ($why -lt $reasons.Count) { '  PHY result: {0}' -f $reasons[$why] }
        if ($Record.Values.Contains('Step')) { '  Last attempted step: {0}' -f $Record.Values.Step }
        if ($Record.Stage -eq 16) {
            $m = $Record.Values.MAC04After
            '  PHY restore write attempted={0}, verified zero={1}' -f ($Record.Values.WriteAttempted -ne 0),($Record.Values.MmdAfter -eq 0)
            if ($m -ne [uint32]::MaxValue) {
                $speed = @('10','100','1000','reserved/unknown')[($m -shr 2) -band 3]
                '  MAC physical link={0}, speed field={1} Mbps, full duplex={2}' -f (($m -band 1) -ne 0),$speed,(($m -band 16) -ne 0)
            }
        }
        if ($Record.Stage -eq 15 -or $Record.Stage -eq 17) {
            $m = $Record.Values.MMD30_0147
            $b = $Record.Values.BMSRSecond
            if ($Record.Stage -eq 15 -and $m -ne [uint32]::MaxValue) {
                '  MMD30:0147 shutdown-residue bit4={0} (pre-restore sample)' -f (($m -band 16) -ne 0)
            }
            if ($b -ne [uint32]::MaxValue -and $b -ne 0xffff -and $b -ne 0) {
                '  PHY BMSR current link={0}, autoneg complete={1} (not an NDIS indication)' -f (($b -band 4) -ne 0),(($b -band 32) -ne 0)
            }
        }
    }
    if ($Record.Stage -ge 18 -and $Record.Stage -le 20) {
        $why = $Record.Values.Reason
        $reasons = @('unpublished DMA qualification completed','hardware precondition rejected',
                     'DMA registration failed','unsupported DMA/CPU alignment','common buffer allocation failed',
                     'raw logical extent outside 32-bit address range','aligned subrange does not fit',
                     'overlapping allocations','overlap with inherited ring','MAC engine or ring base changed','descriptor or zero-fill readback mismatch')
        if ($why -lt $reasons.Count) { '  DMA result: {0}' -f $reasons[$why] }
        if ($Record.Stage -eq 18) {
            '  All buffers freed={0}; no DMA addresses published (M3a may retain until halt).' -f ($Record.Values.Allocated -eq $Record.Values.Freed)
        }
        if ($Record.Stage -eq 19 -and $Record.Values.Extent -lt 4) {
            $name = @('TX ring','RX ring','TX pool','RX pool')[$Record.Values.Extent]
            '  Extent: {0} (NIC logical address, not host physical address)' -f $name
        }
        if ($Record.Stage -eq 20) {
            '  Inherited ring bases unchanged={0}, controls idle={1}' -f (($Record.Values.TXBaseBefore -eq $Record.Values.TXBaseAfter) -and ($Record.Values.RXBaseBefore -eq $Record.Values.RXBaseAfter)),(($Record.Values.TX34 -eq 0) -and ($Record.Values.RX38 -eq 0))
        }
    }
    if ($Record.Stage -eq 21) {
        '  Descriptor verification passed={0} (CPU readback only; no hardware DMA)' -f (($Record.Values.Reason -eq 0) -and ($Record.Values.TXVerified -eq 256) -and ($Record.Values.RXVerified -eq 256) -and ($Record.Values.ZeroBytesVerified -eq 0xc6000))
    }
    if ($Record.Stage -eq 22) {
        $why = $Record.Values.Reason
        $reasons = @('PCIe capability chain read','no capability list','config read failed','not a type 0 header','malformed or cyclic capability list','no PCIe capability found')
        if ($why -lt $reasons.Count) { '  PCI capability result: {0}' -f $reasons[$why] }
        if ($why -eq 0) {
            '  PCIe FLR advertised={0}, transactions pending={1} (sample only; not proof of DMA drain)' -f (($Record.Values.DeviceCapabilities -band 0x10000000) -ne 0),(($Record.Values.DeviceControlStatus -band 0x00200000) -ne 0)
            $irq = $Record.Values.InterruptFlags
            '  MSI present/enabled={0}/{1}, MSI-X present/enabled={2}/{3}' -f (($irq -band 1) -ne 0),(($irq -band 2) -ne 0),(($irq -band 4) -ne 0),(($irq -band 8) -ne 0)
        }
    }
    if ($Record.Stage -eq 23) {
        '  Bus reset interface query succeeded={0}, reference released={1}; no reset issued.' -f (($Record.Values.QueryStatus -eq 0) -and ($Record.Values.HasResetCallback -ne 0)),($Record.Values.ReferenceReleased -ne 0)
        if ($Record.Values.QueryStatus -eq 0) {
            '  Bus reset type mask: 0x{0:X8}' -f $Record.Values.SupportedResetTypes
        }
    }
    if ($Record.Stage -eq 24) {
        '  Disconnected NDIS initialization succeeded={0}, private NDIS buffers verified={1}; DMA unpublished.' -f ($Record.Values.InitializeStatus -eq 0),($Record.Values.NdisBuffersVerified -eq 256)
    }
    if ($Record.Stage -eq 25) {
        $action = $Record.Values.Action
        if ($action -ge 1 -and $action -le 3) { '  NDIS lifecycle: {0}' -f @('pause','restart','halt')[$action-1] }
    }
    if ($Record.Stage -eq 26) {
        '  Halt/failure cleanup: MDLs={0}, NBLs={1}, DMA buffers={2}, deregistered={3}; no published DMA.' -f $Record.Values.MDLsFreed,$Record.Values.NBLsFreed,$Record.Values.DmaBuffersFreed,($Record.Values.DmaDeregistered -ne 0)
    }
    if ($Record.Stage -eq 27) {
        '  Glue live interface: enabled={0}, generation={1}, gate mapped={2}' -f ($Record.Values.InterfaceEnabled -ne 0),$Record.Values.Generation,($Record.Values.GateMapped -ne 0)
    }
    if ($Record.Stage -eq 28) {
        '  Live gate snapshot: status=0x{0:X8}, interfaces={1}, generation={2}, gate=0x{3:X8}; not a DMA lease.' -f $Record.Values.QueryStatus,$Record.Values.InterfaceCount,$Record.Values.Generation,$Record.Values.GateValue
    }
    if ($Record.Stage -eq 29) {
        '  Offline packet self-test: reason={0}, TX submitted={1}, retired={2}, RX accepted={3}, dropped={4}, ring full refused={5}, reverified={6}' -f $Record.Values.Reason,$Record.Values.TXSubmitted,$Record.Values.TXRetired,$Record.Values.RXAccepted,$Record.Values.RXDropped,$Record.Values.FullRingRefused,$Record.Values.Reverified
    }
    if ($Record.Stage -eq 30) {
        '  Idle stop probe: reason={0}, TX pointer stable={1}, RX pointer stable={2}; not proof of DMA drain.' -f $Record.Values.Reason,$Record.Values.TXPointerStable,$Record.Values.RXPointerStable
    }
    if ($Record.Stage -eq 31) {
        '  Inherited-ring rebase: reason={0}, TX restored={1}, RX restored={2}; no new DMA address published.' -f $Record.Values.Reason,$Record.Values.TXRestored,$Record.Values.RXRestored
    }
    if ($Record.Stage -eq 32) {
        '  PCIe idle pending samples: phase={0}, reason={1}, samples={2}, pending={3}; not proof of active DMA drain.' -f $Record.Values.Phase,$Record.Values.Reason,$Record.Values.Samples,$Record.Values.PendingSamples
    }
    if ($Record.Stage -eq 33) {
        '  TX diagnostic: arm status=0x{0:X8}, armed={1}, reached state={2}' -f $Record.Values.ArmStatus,$Record.Values.Armed,$Record.Values.ReachedState
    }
    if ($Record.Stage -eq 34) {
        '  Live TX test: reason={0}, published={1}, completed={2}, polls={3}' -f $Record.Values.Reason,$Record.Values.Published,$Record.Values.Completed,$Record.Values.Polls
    }
    if ($Record.Stage -eq 35) {
        '  Live stop: reason={0}, pending samples={1}, stable samples={2}, retained={3}; cold power cycle required.' -f $Record.Values.StopReason,$Record.Values.PendingSamples,$Record.Values.StableSamples,$Record.Values.Retained
    }
    if ($Record.Stage -eq 36) {
        '  Live buffer guards: reason={0}, idle entries={1}, frame intact={2}, raw guard={3}' -f $Record.Values.GuardStatus,$Record.Values.IdleEntries,$Record.Values.FrameIntact,$Record.Values.RawGuard
    }
    if ($Record.Stage -eq 39) {
        '  Live RX test: reason={0}, published={1}, seen={2}, good={3}, dropped={4}, marker matched={5}, length={6}' -f $Record.Values.Reason,$Record.Values.Published,$Record.Values.Seen,$Record.Values.Good,$Record.Values.Dropped,$Record.Values.Matched,$Record.Values.MatchLength
    }
    if ($Record.Stage -eq 40) {
        '  RX stop: reason={0}, pending samples={1}, stable samples={2}, retained={3}; cold power cycle required.' -f $Record.Values.StopReason,$Record.Values.PendingSamples,$Record.Values.StableSamples,$Record.Values.Retained
    }
    if ($Record.Stage -eq 41) {
        '  RX guards: reason={0}, addresses={1}, ring padding={2}, CPU-owned={3}, raw guard={4}' -f $Record.Values.GuardStatus,$Record.Values.Addresses,$Record.Values.RingPadding,$Record.Values.CPUOwned,$Record.Values.RawGuard
    }
    if ($Record.Stage -eq 42) {
        '  RX diagnostic: armed={0}, reached state={1}, link=0x{2:X8}' -f $Record.Values.Armed,$Record.Values.ReachedState,$Record.Values.Link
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
    if (@(Get-MtsRecord '3053544D2C00000000000000').Count -ne 0) { throw 'unknown stage accepted' }
    $r = @(Get-MtsRecord '3053544D09000000040000C200000000000000C20000000001000000')
    if ($r.Count -ne 1 -or $r[0].Stage -ne 9 -or $r[0].Values.BAR0Low -ne 3254779908 -or $r[0].Values.DecodeValid -ne 1) { throw 'stage 9 decode failed' }
    $r = @(Get-MtsRecord '3053544D0B00000000000000000000000300000003000000500491C80000000000000000')
    if ($r.Count -ne 1 -or $r[0].Stage -ne 11 -or $r[0].Values.RawCount -ne 3 -or $r[0].Values.GateValue -ne 0) { throw 'stage 11 decode failed' }
    $r = @(Get-MtsRecord '3053544D0D00000001000000020000000300000004000000050000000600000007000000')
    if ($r.Count -ne 1 -or $r[0].Stage -ne 13 -or $r[0].Values.ConfigAC -ne 7) { throw 'stage 13 decode failed' }
    $r = @(Get-MtsRecord '3053544d0e0000000000000008000000a203000041940000000000004010000000804d79')
    if ($r.Count -ne 1 -or $r[0].Values.PHYID2 -ne 0x03a2 -or $r[0].Values.PHYID3 -ne 0x9441) { throw 'stage 14 PHY decode failed' }
    $r = @(Get-MtsRecord '3053544d0f000000000000000800000010000000497900004d790000180b000000804d79')
    if ($r.Count -ne 1 -or $r[0].Values.MMD30_0147 -ne 0x10 -or $r[0].Values.BMSRSecond -ne 0x794d) { throw 'stage 15 PHY decode failed' }
    if (((Format-MtsRecord $r[0]) -join ' ') -notmatch 'shutdown-residue bit4=True') { throw 'stage 15 formatted residue missing' }
    $r = @(Get-MtsRecord '3053544d100000000000000007000000100000000000000001000000190b000001000000')
    if ($r.Count -ne 1 -or $r[0].Values.MmdAfter -ne 0 -or $r[0].Values.WriteAttempted -ne 1) { throw 'stage 16 restore decode failed' }
    if (((Format-MtsRecord $r[0]) -join ' ') -notmatch 'MAC physical link=True') { throw 'stage 16 formatted link missing' }
    $r = @(Get-MtsRecord '3053544d1100000000000000697900006d79000000806d790000000000000000190b0000')
    if ($r.Count -ne 1 -or $r[0].Values.BMSRSecond -ne 0x796d -or $r[0].Values.RX38 -ne 0) { throw 'stage 17 status decode failed' }
    $r = @(Get-MtsRecord '3053544d1200000000000000000000008000000040000000040000000400000000200d00')
    if ($r.Count -ne 1 -or $r[0].Values.Allocated -ne 4 -or $r[0].Values.Freed -ne 4) { throw 'stage 18 DMA summary decode failed' }
    $r = @(Get-MtsRecord '3053544d1300000000000000000000000010002000000000008000000040002000400000')
    if ($r.Count -ne 1 -or $r[0].Values.AlignedLow -ne 0x20004000 -or $r[0].Values.UsableLength -ne 0x4000) { throw 'stage 19 extent decode failed' }
    $r = @(Get-MtsRecord '3053544d1400000000000000000000100040001000000010004000100000000000000000')
    if ($r.Count -ne 1 -or $r[0].Values.TXBaseAfter -ne 0x10000000 -or $r[0].Values.RX38 -ne 0) { throw 'stage 20 ring status decode failed' }
    if (((Format-MtsRecord $r[0]) -join ' ') -notmatch 'Inherited ring bases unchanged=True') { throw 'stage 20 formatted state missing' }
    $r = @(Get-MtsRecord '3053544d1500000000000000000100000001000000600c00004000200040102000103020')
    if ($r.Count -ne 1 -or $r[0].Values.TXVerified -ne 256 -or $r[0].Values.ZeroBytesVerified -ne 0xc6000) { throw 'stage 21 decode failed' }
    if (((Format-MtsRecord $r[0]) -join ' ') -notmatch 'Descriptor verification passed=True') { throw 'stage 21 verification missing' }
    $r = @(Get-MtsRecord '3053544d160000000000000003000000500000001060020000000010000020000f000000')
    if ($r.Count -ne 1 -or $r[0].Values.PCIeOffset -ne 0x50 -or $r[0].Values.InterruptFlags -ne 15) { throw 'stage 22 decode failed' }
    if (((Format-MtsRecord $r[0]) -join ' ') -notmatch 'FLR advertised=True, transactions pending=True') { throw 'stage 22 FLR status missing' }
    $r = @(Get-MtsRecord '3053544d1600000004000000010000000000000000000000ffffffffffffffff00000000')
    if (((Format-MtsRecord $r[0]) -join ' ') -match 'FLR advertised=') { throw 'invalid capability result decoded as valid' }
    $r = @(Get-MtsRecord '3053544d1700000000000000380000000100000001000000010000000100000000000000')
    if ($r.Count -ne 1 -or $r[0].Values.ReferenceReleased -ne 1 -or $r[0].Values.SupportedResetTypes -ne 1) { throw 'stage 23 reset decode failed' }
    $r = @(Get-MtsRecord '3053544d1800000000000000000100000001000000010000010000000100000000000000')
    if (((Format-MtsRecord $r[0]) -join ' ') -notmatch 'Disconnected NDIS initialization succeeded=True, private NDIS buffers verified=True') { throw 'stage 24 init decode failed' }
    $r = @(Get-MtsRecord '3053544d1900000003000000010000000100000000000000000000000000000000000000')
    if (((Format-MtsRecord $r[0]) -join ' ') -notmatch 'NDIS lifecycle: halt') { throw 'stage 25 lifecycle decode failed' }
    $r = @(Get-MtsRecord '3053544d1a00000000010000000100000400000001000000000000000000000000000000')
    if (((Format-MtsRecord $r[0]) -join ' ') -notmatch 'MDLs=256, NBLs=256, DMA buffers=4, deregistered=True') { throw 'stage 26 cleanup decode failed' }
    $r = @(Get-MtsRecord '3053544d1b00000000000000010000000100000001000000')
    if ($r.Count -ne 1 -or $r[0].Values.Generation -ne 1 -or $r[0].Values.GateMapped -ne 1) { throw 'stage 27 decode failed' }
    $r = @(Get-MtsRecord '3053544d1c0000000000000001000000010000004d10db90000000000100000001000000')
    if ($r.Count -ne 1 -or $r[0].Values.VendorDevice -ne [uint32]2430275661 -or $r[0].Values.Flags -ne 1) { throw 'stage 28 decode failed' }
    $r = @(Get-MtsRecord '3053544d1d00000000000000010100000101000080000000800000000100000001000000')
    if (((Format-MtsRecord $r[0]) -join ' ') -notmatch 'TX submitted=257, retired=257, RX accepted=128, dropped=128') { throw 'stage 29 decode failed' }
    $r = @(Get-MtsRecord '3053544d1e00000000000000000000000000000018100000181000000100000001000000')
    if ($r.Count -ne 1 -or $r[0].Values.MaskAfter -ne 0x1018 -or $r[0].Values.RXPointerStable -ne 1) { throw 'stage 30 decode failed' }
    $r = @(Get-MtsRecord '3053544d1f00000000000000a00f00105041001000000010004000100100000001000000')
    if ($r.Count -ne 1 -or $r[0].Values.TXOriginal -ne 0x10000fa0 -or $r[0].Values.RXRestored -ne 1) { throw 'stage 31 decode failed' }
    $r = @(Get-MtsRecord '3053544d20000000020000000000000080000000080000000000000010090b0010090b00')
    if (((Format-MtsRecord $r[0]) -join ' ') -notmatch 'phase=2, reason=0, samples=8, pending=0') { throw 'stage 32 decode failed' }
    $r = @(Get-MtsRecord '3053544d21000000000000000100000009000000000000000000000046051000190b0000')
    if ($r.Count -ne 1 -or $r[0].Values.ReachedState -ne 9) { throw 'TX arm record decode failed' }
    $r = @(Get-MtsRecord '3053544d2200000000000000010000000100000001000000104000203c0000b000000000')
    if (((Format-MtsRecord $r[0]) -join ' ') -notmatch 'published=1, completed=1') { throw 'TX completion decode failed' }
    $r = @(Get-MtsRecord '3053544d230000000000000000000000000000000000000008000000faff7f0001000000')
    if ($r.Count -ne 1 -or $r[0].Values.StableSamples -ne 8) { throw 'TX stop decode failed' }
    $r = @(Get-MtsRecord '3053544d24000000000000000080002000000000ff000000010000000100000001000000')
    if ($r.Count -ne 1 -or $r[0].Values.IdleEntries -ne 255) { throw 'TX guard decode failed' }
    $r = @(Get-MtsRecord '3053544d250000000000000000400020008000200090000046051000190b000000000000')
    if ($r.Count -ne 1 -or $r[0].Values.RawBytes -ne 0x9000) { throw 'TX prepublication decode failed' }
    $r = @(Get-MtsRecord '3053544d260000000000000000400020008000200080060046051000190b000000000000')
    if ($r.Count -ne 1 -or $r[0].Values.RawBytes -ne 0x68000) { throw 'RX prepublication decode failed' }
    $r = @(Get-MtsRecord '3053544d270000000000000001000000030000000200000001000000010000003c000000')
    if (((Format-MtsRecord $r[0]) -join ' ') -notmatch 'marker matched=1, length=60') { throw 'RX marker decode failed' }
    $r = @(Get-MtsRecord '3053544d280000000000000000000000000000000000000008000000faff7f0001000000')
    if ($r.Count -ne 1 -or $r[0].Values.StableSamples -ne 8) { throw 'RX stop decode failed' }
    $r = @(Get-MtsRecord '3053544d2900000000000000000100000100000003000000010000003c0000b001000000')
    if ($r.Count -ne 1 -or $r[0].Values.Addresses -ne 256) { throw 'RX guard decode failed' }
    $r = @(Get-MtsRecord '3053544d2a000000000000000100000009000000000000000000000046051000190b0000')
    if ($r.Count -ne 1 -or $r[0].Values.ReachedState -ne 9) { throw 'RX arm decode failed' }
    $r = @(Get-MtsRecord '3053544d2b00000000000000a20300004194000000000000401000001000000000000000')
    if ($r.Count -ne 1 -or $r[0].Values.MmdAfter -ne 0 -or $r[0].Values.PHYID3 -ne 0x9441) { throw 'RX cold boot PHY decode failed' }
    $r = @(Get-MtsRecord '3053544d2c00000009000000010000000040002000800020190b00000000000000000000')
    if ($r.Count -ne 1 -or $r[0].Values.ReachedState -ne 9) { throw 'M7 owner decode failed' }
    $r = @(Get-MtsRecord '3053544d2d000000000000000100000002000000020000003300000000000000190b0000')
    if ($r.Count -ne 1 -or $r[0].Values.TXCompleted -ne 2 -or $r[0].Values.RXGood -ne 51) { throw 'M7 datapath decode failed' }
    $r = @(Get-MtsRecord '3053544d310000000004000064000000c800000080000000200000000a0000002c010000')
    if ($r.Count -ne 1 -or $r[0].Values.TXHighWater -ne 128 -or $r[0].Values.RXHighWater -ne 32) { throw 'M8 batching decode failed' }
    $r = @(Get-MtsRecord '3053544d3200000000000000010000000000000000000000000000000000000008000000')
    if ($r.Count -ne 1 -or $r[0].Values.TXOutstandingBefore -ne 1 -or $r[0].Values.StableSamples -ne 8) { throw 'M9 stop decode failed' }
    $r = @(Get-MtsRecord '3053544d33000000000000000001000000010000010000000100000001000000faff7f00')
    if ($r.Count -ne 1 -or $r[0].Values.TXIdle -ne 256 -or $r[0].Values.Retained -ne 1) { throw 'M9 guard decode failed' }
    $r = @(Get-MtsRecord '3053544d3500000000000000')
    if ($r.Count -ne 1 -or $r[0].Values.StopStatus -ne 0) { throw 'M9 NDIS stop decode failed' }
    'MTS collector decode tests: 46 passed' 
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
                'DEVPKEY_Device_DriverVersion','DEVPKEY_Device_DevNodeStatus',
                'DEVPKEY_Device_DmaRemappingPolicy'
            ) -ErrorAction SilentlyContinue | Format-List KeyName,Data | Out-String
            # PnPUtil only queries OS-owned resources and the installed stack.
            & pnputil.exe /enum-devices /instanceid $d.InstanceId /resources /services /stack |
                Out-String -Width 240
        }
    } catch { 'PnP query failed: ' + $_.Exception.Message }
    ''
    '--- M7 NDIS frontend and network counters ---'
    try {
        Get-PnpDevice -PresentOnly | Where-Object FriendlyName -like '*PS4 Baikal MTS Ethernet*' |
            Format-List Status,Class,FriendlyName,InstanceId,Problem | Out-String
        $net = @(Get-NetAdapter -IncludeHidden | Where-Object InterfaceDescription -like '*PS4 Baikal MTS Ethernet*')
        $net | Format-List Name,InterfaceDescription,Status,LinkSpeed,MacAddress,ifIndex | Out-String
        foreach ($a in $net) {
            Get-NetAdapterStatistics -Name $a.Name | Format-List | Out-String
            Get-NetIPConfiguration -InterfaceIndex $a.ifIndex | Format-List | Out-String
        }
    } catch { 'NDIS frontend query failed: ' + $_.Exception.Message }
    ''
    '--- DMA containment inventory (read-only) ---' 
    try {
        Get-CimInstance -Namespace 'root\Microsoft\Windows\DeviceGuard' -ClassName Win32_DeviceGuard -ErrorAction Stop |
            Select-Object AvailableSecurityProperties,VirtualizationBasedSecurityStatus,SecurityServicesRunning |
            Format-List | Out-String
    } catch { 'DeviceGuard query unavailable: ' + $_.Exception.Message }
    try {
        if (-not ('MtsFirmwareInventory' -as [type])) {
            Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class MtsFirmwareInventory {
    [DllImport("kernel32.dll", SetLastError=true)]
    public static extern uint EnumSystemFirmwareTables(uint provider, IntPtr buffer, uint size);
}
'@
        }
        $provider = [uint32]0x41435049 # ACPI provider signature
        $size = [MtsFirmwareInventory]::EnumSystemFirmwareTables($provider,[IntPtr]::Zero,0)
        if ($size -lt 4 -or $size -gt 65536 -or ($size % 4)) { throw "Unexpected ACPI enumeration size $size" }
        $ptr = [Runtime.InteropServices.Marshal]::AllocHGlobal([int]$size)
        try {
            $got = [MtsFirmwareInventory]::EnumSystemFirmwareTables($provider,$ptr,$size)
            if ($got -lt 4 -or $got -gt $size -or ($got % 4)) { throw "Unexpected ACPI enumeration result $got" }
            $bytes = New-Object byte[] ([int]$got)
            [Runtime.InteropServices.Marshal]::Copy($ptr,$bytes,0,[int]$got)
            $tables = @(for ($i=0; $i -lt $got; $i+=4) { [Text.Encoding]::ASCII.GetString($bytes,$i,4) })
            'ACPI table signatures: ' + ($tables -join ', ')
            'AMD IVRS listed: ' + ($tables -contains 'IVRS')
            'An IVRS table or remapping capability alone does not prove per-device DMA isolation.'
        } finally { [Runtime.InteropServices.Marshal]::FreeHGlobal($ptr) }
    } catch { 'ACPI table inventory unavailable: ' + $_.Exception.Message }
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
    'Note: this collector itself only reads firmware table signatures, PnP, DeviceGuard and System event data. A separately installed glue diagnostic driver performs the bounded gate read during PnP start.'
} | Out-String -Width 240 | Tee-Object -FilePath $OutFile
"Saved $OutFile"



