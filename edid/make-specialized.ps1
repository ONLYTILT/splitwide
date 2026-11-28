# Adds the Microsoft "specialized display" VSDB (version 3, desktop usage = 0,
# third-party usage = 1) to the CTA-861 extension of the monitor's EDID and stores
# the result as a registry EDID override. Run elevated. Undo: remove-specialized.ps1
param(
    [string]$MonitorId = 'XMI3446',
    # 3 = specialized display (flags 0x22: desktop=0, third-party=1, generic display)
    # 2 = HMD for non-Microsoft compositors (flags must be 0, use case 0x07 = VR headset)
    [ValidateSet(2, 3)][int]$Version = 2,
    [switch]$DryRun
)
$Flags = if ($Version -eq 3) { 0x22 } else { 0x07 }
$ErrorActionPreference = 'Stop'

function Fix-Checksum([byte[]]$blk) {
    $sum = 0; for ($i = 0; $i -lt 127; $i++) { $sum += $blk[$i] }
    $blk[127] = [byte]((256 - ($sum % 256)) % 256)
}
function Hex([byte[]]$b) { ($b | ForEach-Object { $_.ToString('X2') }) -join ' ' }

$root = "HKLM:\SYSTEM\CurrentControlSet\Enum\DISPLAY\$MonitorId"
$instances = Get-ChildItem $root
foreach ($inst in $instances) {
    $dp = Join-Path $inst.PSPath 'Device Parameters'
    $ov = Join-Path $dp 'EDID_OVERRIDE'
    if (Test-Path $ov) {
        # already overridden: just rewrite version/flags of our VSDB in place
        $props = Get-ItemProperty $ov
        foreach ($name in ($props.PSObject.Properties.Name | Where-Object { $_ -match '^\d+$' })) {
            $blk = [byte[]]$props.$name
            for ($i = 4; $i -lt 120; $i++) {
                if ($blk[$i] -eq 0x75 -and $blk[$i+1] -eq 0x5C -and $blk[$i+2] -eq 0x12 -and $blk[$i+3] -eq 0xCA) {
                    $blk[$i+4] = [byte]$Version; $blk[$i+5] = [byte]$Flags; Fix-Checksum $blk
                    Write-Output "$($inst.PSChildName): override block $name -> version $Version flags 0x$($Flags.ToString('X2'))"
                    if (-not $DryRun) { New-ItemProperty -Path $ov -Name $name -PropertyType Binary -Value $blk -Force | Out-Null }
                }
            }
        }
        continue
    }
    $edid = [byte[]](Get-ItemProperty $dp).EDID
    if (-not $edid -or $edid.Length -lt 256) { Write-Output "$($inst.PSChildName): no EDID, skip"; continue }
    $nBlocks = $edid.Length / 128
    $blocks = for ($b = 0; $b -lt $nBlocks; $b++) { ,([byte[]]$edid[($b*128)..($b*128+127)]) }

    $ctaIdx = -1
    for ($b = 1; $b -lt $nBlocks; $b++) { if ($blocks[$b][0] -eq 0x02) { $ctaIdx = $b; break } }
    if ($ctaIdx -lt 0) { throw "no CTA-861 extension block" }
    $cta = $blocks[$ctaIdx]

    # already patched?
    $s = Hex $cta
    if ($s -match '5C 12 CA') { Write-Output "$($inst.PSChildName): Microsoft VSDB already present"; continue }

    $d = $cta[2]
    $dataBlocks = [byte[]]$cta[4..($d-1)]
    # walk data blocks; if the last one declares more bytes than present (this monitor's
    # FreeSync VSDB does), pad with zeros so the declared length is honored.
    $p = 0
    while ($p -lt $dataBlocks.Length) { $p += 1 + ($dataBlocks[$p] -band 0x1F) }
    if ($p -gt $dataBlocks.Length) {
        Write-Output "  padding truncated data block with $($p - $dataBlocks.Length) byte(s)"
        $dataBlocks = [byte[]]($dataBlocks + (New-Object byte[] ($p - $dataBlocks.Length)))
    }
    $dtds = New-Object System.Collections.Generic.List[byte[]]
    for ($o = $d; $o + 18 -le 127; $o += 18) {
        if ($cta[$o] -eq 0 -and $cta[$o+1] -eq 0) { break }
        $dtds.Add([byte[]]$cta[$o..($o+17)])
    }

    $guid = [guid]::NewGuid().ToByteArray()
    $vsdb = [byte[]](@(0x75, 0x5C, 0x12, 0xCA, $Version, $Flags) + $guid)   # 22 bytes

    # drop leading DTDs until it fits (they are only extra modes; native 144 Hz lives in DisplayID)
    $dropped = @()
    while ((4 + $dataBlocks.Length + $vsdb.Length + 18 * $dtds.Count) -gt 127) {
        if ($dtds.Count -eq 0) { throw "not enough room in CTA block" }
        $dropped += (Hex $dtds[0]); $dtds.RemoveAt(0)
    }

    $new = New-Object byte[] 128
    $new[0] = 0x02; $new[1] = $cta[1]; $new[3] = $cta[3]
    $pos = 4
    foreach ($x in $dataBlocks) { $new[$pos++] = $x }
    foreach ($x in $vsdb) { $new[$pos++] = $x }
    $new[2] = [byte]$pos
    foreach ($t in $dtds) { foreach ($x in $t) { $new[$pos++] = $x } }
    Fix-Checksum $new
    $blocks[$ctaIdx] = $new

    Write-Output "$($inst.PSChildName): CTA block $ctaIdx patched, dropped DTDs: $($dropped -join ' | ')"
    Write-Output "  new CTA: $(Hex $new)"
    if ($DryRun) { continue }

    New-Item -Path $ov | Out-Null
    for ($b = 0; $b -lt $nBlocks; $b++) {
        New-ItemProperty -Path $ov -Name "$b" -PropertyType Binary -Value $blocks[$b] -Force | Out-Null
    }
    Write-Output "  override written to $ov"
}
