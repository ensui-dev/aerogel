<#
.SYNOPSIS
  Aerogel installer for the Hidizs AP30 (Windows 10/11).

.DESCRIPTION
  Installs, updates or removes Aerogel on a Hidizs AP30 over USB, using the
  player's Rockchip recovery ("maskrom") mode.

  Aerogel is distributed WITHOUT any Hidizs code. The installer builds the
  flash image on your PC from YOUR copy of the official firmware file
  HIFIYF18.IMG (AP30 firmware v1.7.8) or HIFIYF23.IMG (v1.8.3) plus
  aerogel_ap30.bin. Use the file for the version the player runs.

  Safety rules this script follows:
    * It only talks to a player in maskrom mode (USB ID 2207:262D).
    * Before any write it reads the whole firmware area back and saves it in
      .\backups\ (about 28 MB).
    * It only writes when the player holds stock v1.7.8 / v1.8.3 (matching
      the file given), an earlier Aerogel, or one of these with sectors
      1..0x30D left half-written by an interrupted run. Anything else is
      refused.
    * The full rewrites (RestoreFull, RestoreBackup) only write to a player
      whose firmware slot 1 starts with a known AP30 firmware header, and
      only a backup that starts with one (-Force overrides this).
    * Ctrl+C is held back while a write and its read-back run.
    * It writes 781 sectors of firmware slot 1 (LBA 1..0x30D) and reads them
      back to confirm. The second firmware slot, the music area and the SD
      card are never touched.
    * It never erases, never uploads a loader and never reformats anything.

.EXAMPLE
  .\Install-Aerogel.ps1                  # menu
  .\Install-Aerogel.ps1 -Action Install
  .\Install-Aerogel.ps1 -Action Restore  # back to stock firmware
  .\Install-Aerogel.ps1 -Action SdCard -SdDrive E:
  .\Install-Aerogel.ps1 -Action Image -OutDir out   # build only, no player
#>
[CmdletBinding()]
param(
    [ValidateSet('Menu', 'Install', 'Restore', 'RestoreFull', 'RestoreBackup', 'Backup', 'Check', 'SdCard', 'Image')]
    [string]$Action = 'Menu',
    [string]$Stock,           # path to HIFIYF18.IMG (searched for if omitted)
    [string]$Bin,             # path to aerogel_ap30.bin (default: next to this script)
    [string]$SdDrive,         # e.g. E:  (SdCard action)
    [string]$BackupFile,      # RestoreBackup action
    [string]$OutDir,          # Image action
    [switch]$Yes,             # do not ask for confirmation
    [switch]$Force            # RestoreFull / RestoreBackup: write even without a known AP30 header
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2

# ---- constants -----------------------------------------------------------------
# Stock AP30 firmware files Aerogel can be installed over. Both share the layout
# below (module 0 at the same file offset, load address and stack); the data
# section offset is read from the file. Module 1 differs between them (v1.7.8:
# 0x030815C4..0x03082C68, v1.8.3: 0x03081A94..0x03083138), so it is switched off
# in the table instead of being relied on.
$KNOWN = @(
    @{ Ver = '1.7.8'; Name = 'HIFIYF18'; Sha = 'C7601873CB3BE8D1320225C69669E504576F7BCB1126595A9040492338E79840' },
    @{ Ver = '1.8.3'; Name = 'HIFIYF23'; Sha = '79D186F5F2FE60E46A3FF3A54F91221675FDFE2802654F7FAB8D046F12AABA55' }
)
$FILES_TEXT  = 'HIFIYF18.IMG (v1.7.8) or HIFIYF23.IMG (v1.8.3)'
# SHA-256 of the first sector (the RKnanoFW header) of every official AP30
# firmware file known. Firmware slot 1 starts with this sector after a stock
# update, an Aerogel install (which writes from sector 1 on) and a full
# rewrite, so it tells an AP30 from another player with the same Rockchip
# loader USB ID (the Snowsky Echo Mini also shows up as 2207:262D).
$AP30_HEADERS = @{
    '8B3574C6A2C7A85081F4DA3A631358BAA19BA0EC2DCEE92B3BB824E7AB35494E' = 'HIFIYF26 (2026-07-23)'
    '4BEFDC40F0CE7F0BEEC81D62BCEE277EE708C3650C12B67109846850DA098F43' = 'HIFIYF05 (2026-08-19)'
    'D1ABCB919D0D5BE000139F6907E320004B8FEB3253C580BA8D4C2F8A30144132' = 'HIFIYF18 v1.7.8'
    '677605D362E78DB86FBBE0BB7E84BE86BF746F53FE465E8F7B57B0A7936350F1' = 'HIFIYF23 v1.8.3'
}
# Sector of each header's copy (header.size / 512). A full rewrite cut in its
# first chunk can leave sector 0 erased; the copy then still tells an AP30.
$AP30_HEADER_COPY_LBA = @{
    '8B3574C6A2C7A85081F4DA3A631358BAA19BA0EC2DCEE92B3BB824E7AB35494E' = 55584
    '4BEFDC40F0CE7F0BEEC81D62BCEE277EE708C3650C12B67109846850DA098F43' = 55776
    'D1ABCB919D0D5BE000139F6907E320004B8FEB3253C580BA8D4C2F8A30144132' = 56448
    '677605D362E78DB86FBBE0BB7E84BE86BF746F53FE465E8F7B57B0A7936350F1' = 56512
}
$FW1_SECTORS = 57344          # firmware slot 1 = IMG bytes 0 .. 57344*512
$RUN_BASE    = 0x03050000     # module 0 run address
$STACK_TOP   = 0x03004000     # first word of every Aerogel build
$LEN_FIELD   = 0x210          # module 0 code length (module table entry 0, word 2)
# The boot loader copies modules 0, 1 and 2 before it jumps. Module 1 is the
# stock boot overlay; left in the table it is copied over our code, so its code
# and data lengths are set to 0. (Module 2 is empty in both stock files.)
$M1_CODE_LEN = 0x230          # module 1 code length (entry 1, word 2)
$M1_DATA_LEN = 0x23C          # module 1 data length (entry 1, word 5)
$M1_BSS_LEN  = 0x244          # module 1 bss length (entry 1, word 7): 0 in stock
$WIN_OFF     = 0x29A8C        # module 0 code in the IMG
$WIN_MAX     = 0x38000        # largest code window (ends at 0x03088000)
$FIRST_LBA   = 1
$LAST_LBA    = [int][Math]::Floor(($WIN_OFF + $WIN_MAX - 1) / 512)   # 0x30D
$COUNT       = $LAST_LBA - $FIRST_LBA + 1                             # 781

$Here    = $PSScriptRoot
$Tool    = Join-Path $Here 'rkdeveloptool\rkdeveloptool.exe'
$Work    = Join-Path $Here 'work'
$Backups = Join-Path $Here 'backups'

# ---- output helpers ---------------------------------------------------------
function Say($m)  { Write-Host $m }
function Good($m) { Write-Host $m -ForegroundColor Green }
function Warn($m) { Write-Host $m -ForegroundColor Yellow }
function Fail($m) { Write-Host ""; Write-Host "STOPPED: $m" -ForegroundColor Red; Write-Host "Nothing more was written to the player."; throw 'aerogel-stop' }
function Step($m) { Write-Host ""; Write-Host "== $m ==" -ForegroundColor Cyan }
function Confirm-Action($q) {
    if ($Yes) { return $true }
    $a = Read-Host "$q [y/N]"
    return $a -match '^(y|yes)$'
}
function Hex($v) { '0x{0:X}' -f $v }

function Get-Sha([byte[]]$b, [int]$off = 0, [int]$len = -1) {
    if ($len -lt 0) { $len = $b.Length - $off }
    $h = [Security.Cryptography.SHA256]::Create()
    try { return ([BitConverter]::ToString($h.ComputeHash($b, $off, $len)) -replace '-', '') }
    finally { $h.Dispose() }
}
function Get-FileSha($p) { (Get-FileHash -LiteralPath $p -Algorithm SHA256).Hash }
function U32([byte[]]$b, [int]$o) { [BitConverter]::ToUInt32($b, $o) }
function Slice([byte[]]$b, [int]$o, [int]$n) { $r = New-Object byte[] $n; [Array]::Copy($b, $o, $r, 0, $n); return $r }

# ---- inputs -----------------------------------------------------------------
function Find-Stocks {
    if ($Stock) {
        if (-not (Test-Path -LiteralPath $Stock)) { Fail "stock firmware file not found: $Stock" }
        return @((Resolve-Path -LiteralPath $Stock).Path)
    }
    $found = @()
    $dirs = @($Here, (Split-Path $Here), (Join-Path $env:USERPROFILE 'Downloads'), (Join-Path $env:USERPROFILE 'Desktop'), (Get-Location).Path)
    foreach ($k in $KNOWN) {
        foreach ($d in $dirs) {
            if (-not $d -or -not (Test-Path -LiteralPath $d)) { continue }
            $f = Get-ChildItem -LiteralPath $d -Filter ($k.Name + '*.IMG') -File -ErrorAction SilentlyContinue | Select-Object -First 1
            if ($f) { $found += $f.FullName; break }
        }
    }
    if ($found.Count -gt 0) { return $found }
    Warn "Could not find the official AP30 firmware file: $FILES_TEXT."
    Say  "Use the file for the version your player runs now (Settings > About on the stock firmware)."
    Say  "Download it from Hidizs, then choose it in the window that opens,"
    Say  "or put it next to this script and run the installer again."
    try {
        Add-Type -AssemblyName System.Windows.Forms
        $dlg = New-Object System.Windows.Forms.OpenFileDialog
        $dlg.Title = "Select $FILES_TEXT (Hidizs AP30 firmware)"
        $dlg.Filter = 'AP30 firmware (*.IMG)|*.IMG|All files (*.*)|*.*'
        if ($dlg.ShowDialog() -eq 'OK') { return @($dlg.FileName) }
    } catch { }
    Fail "the official firmware file is needed ($FILES_TEXT). See docs/ap30/Installation.md, step 1."
}

# Every usable stock file found: @{ Ver; Path; Bytes; DataOff }.
function Read-Stocks {
    $list = @()
    foreach ($p in Find-Stocks) {
        $sha = Get-FileSha $p
        $k = $KNOWN | Where-Object { $_.Sha -eq $sha } | Select-Object -First 1
        if (-not $k) {
            if ($Stock) { Fail "$p is not a supported AP30 firmware file (SHA-256 does not match $FILES_TEXT)." }
            Warn "Skipping $p (not an unmodified $FILES_TEXT)."
            continue
        }
        $b = [IO.File]::ReadAllBytes($p)
        # The layout this script relies on.
        $base = U32 $b 0x200
        if ($base -ne $RUN_BASE -or (U32 $b 0x20C) -ne $RUN_BASE) { Fail "unexpected module table in $p" }
        $codeLoad = U32 $b 0x208
        if (0x200 + $codeLoad - $base -ne $WIN_OFF) { Fail "unexpected module 0 offset in $p" }
        $dataOff = 0x200 + (U32 $b 0x214) - $base
        $dataLen = U32 $b 0x21C
        if ((U32 $b 0x218) -ne $STACK_TOP -or $dataOff -lt $WIN_OFF -or $dataOff + $dataLen -gt $WIN_OFF + $WIN_MAX) {
            Fail "unexpected module 0 data section in $p"
        }
        if ((U32 $b $M1_BSS_LEN) -ne 0) { Fail "unexpected module 1 in $p" }
        Say ("Stock firmware v{0}: {1}" -f $k.Ver, $p)
        $list += @{ Ver = $k.Ver; Path = $p; Bytes = $b; DataOff = $dataOff }
    }
    if ($list.Count -eq 0) { Fail "no usable stock firmware file ($FILES_TEXT)." }
    return ,$list
}

# The stock file the player's firmware belongs to: @{ Stock; State } or $null.
function Select-Stock($stocks, [byte[]]$live) {
    foreach ($st in $stocks) {
        $state = Get-State $st $live
        if ($state -ne 'unknown') { return @{ Stock = $st; State = $state } }
    }
    return $null
}

# One stock file for actions that do not depend on the player (full restore,
# image): the only one found, or the user's pick.
function Pick-Stock($stocks) {
    if ($stocks.Count -eq 1) { return $stocks[0] }
    Say "More than one stock firmware file was found:"
    for ($i = 0; $i -lt $stocks.Count; $i++) { Say ("  {0}. v{1}  {2}" -f ($i + 1), $stocks[$i].Ver, $stocks[$i].Path) }
    $n = 0
    $pick = Read-Host "Which version (number)"
    if (-not [int]::TryParse($pick, [ref]$n) -or $n -lt 1 -or $n -gt $stocks.Count) { Fail "no such file" }
    return $stocks[$n - 1]
}

function Unknown-Firmware {
    Fail ("the player's firmware is not a stock version this installer knows, and not Aerogel. " +
          "Supported: stock v1.7.8 and v1.8.3 (put the matching file, $FILES_TEXT, next to the installer). " +
          "Or update the player with the official Hidizs updater first, or use 'Restore stock firmware (full rewrite)'.")
}

function Read-Bin {
    $p = if ($Bin) { $Bin } else { Join-Path $Here 'aerogel_ap30.bin' }
    if (-not (Test-Path -LiteralPath $p)) { Fail "aerogel_ap30.bin not found ($p). Download the release zip and extract all of it." }
    $b = [IO.File]::ReadAllBytes((Resolve-Path -LiteralPath $p).Path)
    $sumFile = Join-Path (Split-Path (Resolve-Path -LiteralPath $p).Path) 'aerogel_ap30.bin.sha256'
    if (Test-Path -LiteralPath $sumFile) {
        $want = ((Get-Content -LiteralPath $sumFile -Raw).Trim() -split '\s+')[0].ToUpper()
        if ((Get-Sha $b) -ne $want) { Fail "aerogel_ap30.bin is damaged (checksum mismatch). Download it again." }
    }
    if ($b.Length -lt 1024 -or $b.Length -gt $WIN_MAX) { Fail "aerogel_ap30.bin has the wrong size ($($b.Length) bytes)" }
    if ((U32 $b 0) -ne $STACK_TOP) { Fail "aerogel_ap30.bin is not an Aerogel build (bad vector table)" }
    Say ("Aerogel build: {0} ({1} bytes)" -f $p, $b.Length)
    return $b
}

# ---- image ------------------------------------------------------------------
# Stock fw1 with module 0 replaced by Aerogel. Same result as ap30/tools/make_image.py.
function New-Fw1Image($stock, [byte[]]$prog) {
    $img = Slice $stock.Bytes 0 ($FW1_SECTORS * 512)
    $len = ($prog.Length + 3) -band (-bnot 3)
    [Array]::Copy([BitConverter]::GetBytes([uint32]$len), 0, $img, $LEN_FIELD, 4)
    # Module 1 off: the loader would otherwise copy it over our code.
    [Array]::Clear($img, $M1_CODE_LEN, 4)
    [Array]::Clear($img, $M1_DATA_LEN, 4)
    [Array]::Clear($img, $WIN_OFF, $len)
    [Array]::Copy($prog, 0, $img, $WIN_OFF, $prog.Length)
    # The boot loader enters through the first two words of module 0's data section.
    [Array]::Copy($prog, 0, $img, $stock.DataOff, 8)
    return $img
}
function Get-Range([byte[]]$fw1) { Slice $fw1 ($FIRST_LBA * 512) ($COUNT * 512) }

# What the player holds: 'stock', 'aerogel' (only module 0 and the module 1
# lengths differ from stock), 'partial' (stock outside sectors
# FIRST_LBA..LAST_LBA, something else inside: most likely a write that did not
# finish) or 'unknown'. Install and Restore rewrite that whole range, so both
# may run on 'partial'. (A write cut off cleanly usually still reads as
# 'aerogel': the stock module 0 also starts with STACK_TOP.)
function Get-State($stock, [byte[]]$live) {
    $s = $stock.Bytes
    if ($live.Length -ne $FW1_SECTORS * 512) { return 'unknown' }
    if ((Get-Sha $live) -eq (Get-Sha $s 0 ($FW1_SECTORS * 512))) { return 'stock' }
    # Outside the range Install and Restore write, every byte must be stock.
    $rngEnd = ($FIRST_LBA + $COUNT) * 512
    if ((Get-Sha $live 0 ($FIRST_LBA * 512)) -ne (Get-Sha $s 0 ($FIRST_LBA * 512)) -or
        (Get-Sha $live $rngEnd ($FW1_SECTORS * 512 - $rngEnd)) -ne (Get-Sha $s $rngEnd ($FW1_SECTORS * 512 - $rngEnd))) {
        return 'unknown'
    }
    $winEnd = $WIN_OFF + $WIN_MAX
    $parts = @(@(0, $LEN_FIELD),
               @(($LEN_FIELD + 4), ($M1_CODE_LEN - $LEN_FIELD - 4)),
               @(($M1_CODE_LEN + 4), ($M1_DATA_LEN - $M1_CODE_LEN - 4)),
               @(($M1_DATA_LEN + 4), ($WIN_OFF - $M1_DATA_LEN - 4)),
               @($winEnd, ($FW1_SECTORS * 512 - $winEnd)))
    foreach ($p in $parts) {
        if ((Get-Sha $live $p[0] $p[1]) -ne (Get-Sha $s $p[0] $p[1])) { return 'partial' }
    }
    # Module 1 lengths: stock (installs made by older installers) or both 0.
    $m1Code = U32 $live $M1_CODE_LEN
    $m1Data = U32 $live $M1_DATA_LEN
    $m1Stock = ($m1Code -eq (U32 $s $M1_CODE_LEN)) -and ($m1Data -eq (U32 $s $M1_DATA_LEN))
    if (-not $m1Stock -and ($m1Code -ne 0 -or $m1Data -ne 0)) { return 'partial' }
    if ((U32 $live $WIN_OFF) -ne $STACK_TOP -or (U32 $live $stock.DataOff) -ne $STACK_TOP) { return 'partial' }
    return 'aerogel'
}

# Which official AP30 firmware the first sector (or, if sector 0 is damaged,
# that firmware's header copy) belongs to, or $null.
function Get-Ap30Header([byte[]]$fw1) {
    if ($fw1.Length -lt 512) { return $null }
    $hit = $AP30_HEADERS[(Get-Sha $fw1 0 512)]
    if ($hit) { return $hit }
    foreach ($h in $AP30_HEADER_COPY_LBA.Keys) {
        $lba = $AP30_HEADER_COPY_LBA[$h]
        if ($fw1.Length -ge ($lba + 1) * 512 -and (Get-Sha $fw1 ($lba * 512) 512) -eq $h) {
            return $AP30_HEADERS[$h] + ' (sector 0 damaged, found by its header copy)'
        }
    }
    return $null
}
function Show-PartialNote($stock) {
    $v = $stock.Ver
    Warn ("Sectors $FIRST_LBA..$(Hex $LAST_LBA) of firmware slot 1 hold neither stock v$v nor a complete Aerogel build, " +
          "most likely because an earlier write did not finish. Everything else is stock v$v. " +
          "Install or Restore writes these sectors again and repairs it.")
}

# ---- player (maskrom) -------------------------------------------------------
function Test-Tool {
    if (-not (Test-Path -LiteralPath $Tool)) { Fail "rkdeveloptool is missing ($Tool). Extract the whole release zip, keep the folders." }
}
function Invoke-Rk([string[]]$a) {
    $out = & $Tool @a 2>&1 | Out-String
    return $out
}
function Get-UsbState {
    $ld = Invoke-Rk @('ld')
    if ($ld -match 'Vid=0x2207,\s*Pid=0x262d.*Maskrom') { return 'ready' }
    $pnp = @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -like 'USB\VID_2207&PID_262D*' })
    if ($pnp.Count -gt 0) { return 'nodriver' }
    return 'absent'
}
function Show-MaskromHelp {
    Say ""
    Say "Put the AP30 in recovery (maskrom) mode:"
    Say "  1. Connect the player to this PC with a data USB cable and switch it on."
    Say "  2. Hold D-pad RIGHT and POWER together. After about 5 seconds the player"
    Say "     switches off (screen goes dark)."
    Say "  3. Release POWER only. Keep holding RIGHT until the PC plays its"
    Say "     'device connected' sound, then release RIGHT."
    Say "  The screen stays dark; that is normal."
}
function Show-DriverHelp {
    Warn "The player is in maskrom mode, but Windows has no driver for it yet (one-time setup)."
    Say  "  1. Download Zadig from https://zadig.akeo.ie and run it."
    Say  "  2. Options > List All Devices."
    Say  "  3. Pick the device whose USB ID is 2207 262D (often 'Unknown Device')."
    Say  "  4. Driver: WinUSB. Click 'Install Driver' (or 'Replace Driver') and wait."
    Say  "  Full guide with pictures: docs/ap30/Installation.md"
    if (-not $Yes -and (Confirm-Action "Open the Zadig website now?")) { Start-Process 'https://zadig.akeo.ie' }
}
function Wait-Player {
    Test-Tool
    Step "Looking for the player"
    $st = Get-UsbState
    $deadline = (Get-Date).AddMinutes(5)
    $shown = ''
    while ($st -ne 'ready') {
        if ($st -ne $shown) {
            if ($st -eq 'absent') { Show-MaskromHelp } else { Show-DriverHelp }
            Say ""
            Say "Waiting for the player... (Ctrl+C to cancel)"
            $shown = $st
        }
        if ((Get-Date) -gt $deadline) { Fail "no player in maskrom mode after 5 minutes" }
        Start-Sleep -Seconds 2
        $st = Get-UsbState
    }
    $td = Invoke-Rk @('td')
    if ($td -notmatch 'Test Device OK') { Fail "the player did not answer the test command: $td`nUnplug it, hold POWER 15 s, and enter maskrom again." }
    Good "Player found in maskrom mode."
}
# The sectors, or $null when the read fails.
function Get-Sectors([int]$lba, [int]$count, [string]$name) {
    New-Item -ItemType Directory -Force $Work | Out-Null
    $p = Join-Path $Work $name
    Remove-Item -LiteralPath $p -ErrorAction SilentlyContinue
    # A file left from an earlier read must not pass as this read's result.
    if (Test-Path -LiteralPath $p) { return $null }
    $null = Invoke-Rk @('rl', "$lba", "$count", $p)
    if (-not (Test-Path -LiteralPath $p) -or (Get-Item -LiteralPath $p).Length -ne [long]$count * 512) { return $null }
    return [IO.File]::ReadAllBytes($p)
}
function Read-Sectors([int]$lba, [int]$count, [string]$name) {
    $b = Get-Sectors $lba $count $name
    if ($null -eq $b) {
        Fail ("reading {0} sectors at {1} failed. Re-plug the cable (avoid USB hubs) and try again." -f $count, (Hex $lba))
    }
    return $b
}
function Read-Fw1 {
    Say "Reading the player's firmware area (28 MB, about 20 s)..."
    return Read-Sectors 0 $FW1_SECTORS 'fw1-live.bin'
}
function Save-Backup([byte[]]$fw1, [string]$state) {
    New-Item -ItemType Directory -Force $Backups | Out-Null
    $name = 'ap30-fw1-{0}-{1}.bin' -f $state, (Get-Date -Format 'yyyyMMdd-HHmmss')
    $p = Join-Path $Backups $name
    [IO.File]::WriteAllBytes($p, $fw1)
    Good "Backup saved: $p"
}
function Write-Sectors([int]$lba, [byte[]]$data, [string]$what) {
    if ($data.Length % 512) { Fail "internal: $what is not whole sectors" }
    $n = $data.Length / 512
    New-Item -ItemType Directory -Force $Work | Out-Null
    $p = Join-Path $Work 'to-write.bin'
    [IO.File]::WriteAllBytes($p, $data)
    Say ("Writing {0}: {1} sectors at {2}... do not unplug" -f $what, $n, (Hex $lba))
    # Ctrl+C cannot stop a write half-way: while the console treats Ctrl+C as
    # input, it sends no Ctrl+C event to this script or to rkdeveloptool.
    $ctrlC = $null
    $out = ''
    $back = $null
    try { $ctrlC = [Console]::TreatControlCAsInput; [Console]::TreatControlCAsInput = $true } catch { }
    try {
        try { $out = Invoke-Rk @('wl', "$lba", $p) } catch { $out = "$_" }
        try { $back = Get-Sectors $lba $n 'readback.bin' } catch { $back = $null }
    } finally {
        if ($null -ne $ctrlC) {
            try {
                [Console]::TreatControlCAsInput = $ctrlC
                while ([Console]::KeyAvailable) { [void][Console]::ReadKey($true) }
            } catch { }
        }
    }
    if ($null -eq $back) { Stop-WriteFailed $out 'the write could not be read back (the player stopped answering).' }
    if ((Get-Sha $back) -ne (Get-Sha $data)) { Stop-WriteFailed $out 'the read-back does not match what was written.' }
    Good "Written and verified (read-back identical)."
}
function Stop-WriteFailed([string]$out, [string]$why) {
    if ($out.Trim()) { Write-Host $out.Trim() }
    Write-Host ""
    Write-Host "STOPPED: $why" -ForegroundColor Red
    Write-Host "Firmware slot 1 may now be only partly written. The boot loader and its" -ForegroundColor Red
    Write-Host "recovery mode are not affected, so this can always be repaired:" -ForegroundColor Red
    Say "  - Do NOT start the player normally (a half-written firmware may not boot)."
    Say "  - If it dropped off USB: plug it in again and enter recovery mode the usual"
    Say "    way (hold D-pad RIGHT and POWER; on a player that does not react, keep"
    Say "    holding: a hardware reset comes after about 8 seconds)."
    Say "  - Run this installer again and choose the same action: it recognises the"
    Say "    half-written sectors and writes them again."
    Say "  - If it still fails, use 'Restore stock firmware (full rewrite)', or write"
    Say "    back (-Action RestoreBackup) the backup saved before the FIRST attempt."
    Say "    Backups saved by later attempts hold the half-written slot: do not use those."
    throw 'aerogel-stop'
}
function Show-Restart {
    Say ""
    Say "Restart the player:"
    Say "  1. Unplug the USB cable."
    Say "  2. Hold POWER for 10-15 seconds (forces it off)."
    Say "  3. Press POWER to switch it on."
}

# ---- actions ----------------------------------------------------------------
function Invoke-Install {
    Step "Checking files"
    $stocks = Read-Stocks
    $prog = Read-Bin
    Wait-Player
    Step "Checking what is on the player"
    $live = Read-Fw1
    $sel = Select-Stock $stocks $live
    if (-not $sel) { Save-Backup $live 'unknown'; Unknown-Firmware }
    $stock = $sel.Stock
    $state = $sel.State
    $img = New-Fw1Image $stock $prog
    $range = Get-Range $img
    if ((Get-Sha (Get-Range $live)) -eq (Get-Sha $range)) {
        Good "This Aerogel build is already installed. Nothing to write."
        Show-Restart; Offer-SdCard; return
    }
    if ($state -eq 'stock') { Say ("The player runs stock firmware v{0}." -f $stock.Ver) }
    elseif ($state -eq 'partial') { Show-PartialNote $stock }
    else { Say ("The player runs another Aerogel build (on v{0}); it will be updated." -f $stock.Ver) }
    Save-Backup $live $state
    if (-not (Confirm-Action "Install Aerogel now?")) { Say "Cancelled. Nothing was written."; return }
    Step "Installing"
    Write-Sectors $FIRST_LBA $range 'Aerogel'
    Good "Aerogel is installed."
    Show-Restart
    Offer-SdCard
}

# The SD card files (fonts, decoders, aerogel.apx) are part of Aerogel and
# must match the firmware, so an install or update is only finished once they
# are on the card: this step is not optional.
function Offer-SdCard {
    if ($SdDrive -and (Invoke-SdCard)) { return }
    Say ""
    Step "Last step: the SD card (required)"
    Say "Aerogel keeps part of itself on the SD card (Library, playlists, quick"
    Say "settings, games, decoders). The files must match this firmware."
    Say "  1. Restart the player as above."
    Say "  2. Plug it in and choose 'USB storage' on the player"
    Say "     (or put its microSD card in a card reader)."
    while ($true) {
        [void](Read-Host "Press Enter when the card shows up on this PC")
        $ok = $false
        try { $ok = Invoke-SdCard } catch { if ("$_" -ne 'aerogel-stop') { Write-Host "Error: $_" -ForegroundColor Red } }
        if ($ok) {
            Good "Aerogel is fully installed."
            return
        }
        Warn "The SD card is not set up yet. The install is not finished without it."
    }
}

function Invoke-Restore {
    Step "Checking files"
    $stocks = Read-Stocks
    Wait-Player
    Step "Checking what is on the player"
    $live = Read-Fw1
    $sel = Select-Stock $stocks $live
    if (-not $sel) {
        Save-Backup $live 'unknown'
        Fail ("the player's firmware does not match any stock file found ($FILES_TEXT). " +
              "Put the file for the version the player had before Aerogel next to the installer, " +
              "or use 'Restore stock firmware (full rewrite)'.")
    }
    $stock = $sel.Stock
    $state = $sel.State
    if ($state -eq 'stock') { Good ("The player already runs stock firmware v{0}. Nothing to write." -f $stock.Ver); Show-Restart; return }
    if ($state -eq 'partial') { Show-PartialNote $stock }
    Save-Backup $live $state
    if (-not (Confirm-Action ("Put stock firmware v{0} back?" -f $stock.Ver))) { Say "Cancelled. Nothing was written."; return }
    Step "Restoring stock firmware"
    Write-Sectors $FIRST_LBA (Slice $stock.Bytes ($FIRST_LBA * 512) ($COUNT * 512)) 'stock firmware'
    Good "Stock firmware restored."
    Show-Restart
}

# Last resort: rewrite the whole firmware slot 1 from the stock file.
function Invoke-RestoreFull([byte[]]$body, [string]$what) {
    Wait-Player
    Step "Reading the player first"
    $live = Read-Fw1
    if ((Get-Sha $live) -eq (Get-Sha $body)) { Good "The player already holds exactly this. Nothing to write."; Show-Restart; return }
    Save-Backup $live 'before-full-restore'
    $hdr = Get-Ap30Header $live
    if ($hdr) { Say "Firmware slot 1 starts with the AP30 firmware header of $hdr." }
    elseif ($Force) { Warn "Firmware slot 1 does not start with a known AP30 firmware header (-Force given)." }
    else {
        Fail ("firmware slot 1 of the connected player does not start with the header of any official " +
              "AP30 firmware this installer knows. Other players use the same Rockchip USB ID " +
              "(2207:262D), for example the Snowsky Echo Mini, so nothing is written. If you are sure " +
              "this is an AP30 (for example one running a newer stock version), run the full rewrite " +
              "again from the command line with -Force.")
    }
    Warn "This rewrites the whole firmware slot 1 (57344 sectors) with $what."
    Warn "Use it only when the normal install/restore refuses. Your music and the SD card are not touched."
    if (-not $Yes) {
        $a = Read-Host "Type YES to continue"
        if ($a -cne 'YES') { Say "Cancelled. Nothing was written."; return }
    }
    Step "Writing"
    Write-Sectors 0 $body $what
    Good "Done."
    Show-Restart
}

function Invoke-Backup {
    Wait-Player
    $live = Read-Fw1
    $state = 'unknown'
    try { $sel = Select-Stock (Read-Stocks) $live; if ($sel) { $state = $sel.State } } catch { }
    Save-Backup $live $state
}

function Invoke-Check {
    Step "Checking files"
    $stocks = Read-Stocks
    $prog = $null
    try { $prog = Read-Bin } catch { Warn "(no usable aerogel_ap30.bin; checking the player only)" }
    Wait-Player
    $live = Read-Fw1
    $sel = Select-Stock $stocks $live
    Say ""
    if (-not $sel) { Say "Player firmware: unknown (not a stock file found here, not Aerogel)"; Show-Restart; return }
    $stock = $sel.Stock
    Say ("Player firmware: {0} (v{1})" -f $sel.State, $stock.Ver)
    if ($sel.State -eq 'partial') { Show-PartialNote $stock }
    if ($prog) {
        $same = (Get-Sha (Get-Range $live)) -eq (Get-Sha (Get-Range (New-Fw1Image $stock $prog)))
        Say ("This Aerogel build installed: {0}" -f $(if ($same) { 'yes' } else { 'no' }))
    }
    Show-Restart
}

function Invoke-Image {
    if (-not $OutDir) { Fail "-OutDir is needed for the Image action" }
    $stock = Pick-Stock (Read-Stocks)
    $prog = Read-Bin
    $img = New-Fw1Image $stock $prog
    New-Item -ItemType Directory -Force $OutDir | Out-Null
    $range = Get-Range $img
    [IO.File]::WriteAllBytes((Join-Path $OutDir 'image_sectors.bin'), $range)
    Good ("image_sectors.bin: LBA {0}, {1} sectors, SHA-256 {2}" -f $FIRST_LBA, $COUNT, (Get-Sha $range))
}

function Invoke-SdCard {
    $src = Join-Path $Here 'sd'
    if (-not (Test-Path -LiteralPath (Join-Path $src '.rechord'))) { Fail "the sd folder is missing next to this script. Extract the whole release zip." }
    $drive = $SdDrive
    if (-not $drive) {
        $vols = @(Get-Volume -ErrorAction SilentlyContinue | Where-Object { $_.DriveType -eq 'Removable' -and $_.DriveLetter })
        if ($vols.Count -eq 0) {
            Warn "No removable drive found."
            Say  "Insert the microSD card in a card reader, or switch on the player with Aerogel,"
            Say  "plug it in and choose 'USB storage'. Then run this option again."
            return
        }
        Say "Removable drives:"
        $i = 1
        foreach ($v in $vols) {
            Say ("  {0}. {1}:  {2,-6} {3,8:N1} GB  {4}" -f $i, $v.DriveLetter, $v.FileSystem, ($v.Size / 1GB), $v.FileSystemLabel)
            $i++
        }
        $pick = Read-Host "Number of the AP30's SD card (Enter = cancel)"
        if (-not $pick) { return }
        $n = 0
        if (-not [int]::TryParse($pick, [ref]$n) -or $n -lt 1 -or $n -gt $vols.Count) { Fail "no such drive" }
        $drive = "$($vols[$n - 1].DriveLetter):"
    }
    $drive = $drive.TrimEnd('\')
    if ($drive -notmatch '^[A-Za-z]:$') { Fail "drive must look like E:" }
    $vol = Get-Volume -DriveLetter $drive[0] -ErrorAction SilentlyContinue
    if (-not $vol) { Fail "drive $drive not found" }
    if ($vol.FileSystem -notin @('FAT32', 'exFAT', 'FAT')) {
        Fail ("$drive is formatted {0}. Aerogel reads FAT32 and exFAT only. " -f $vol.FileSystem +
              "Back up the card and format it as FAT32 or exFAT first (see docs/ap30/SD-Card.md).")
    }
    if ($vol.DriveType -ne 'Removable') { Warn "$drive is not a removable drive." ; if (-not (Confirm-Action "Use it anyway?")) { return } }
    if ($vol.SizeRemaining -lt 8MB) { Fail "$drive needs at least 8 MB free" }
    $dst = "$drive\.rechord"
    New-Item -ItemType Directory -Force $dst | Out-Null
    # Every file under sd\.rechord, sub-folders included (codecs\*.bin are
    # the decoders for ALAC / AAC / Vorbis / Opus). Other files already on the
    # card's .rechord (library, settings) are left alone.
    $root = (Resolve-Path -LiteralPath (Join-Path $src '.rechord')).Path
    foreach ($f in Get-ChildItem -LiteralPath $root -File -Recurse) {
        $rel = $f.FullName.Substring($root.Length).TrimStart('\')
        $to = Join-Path $dst $rel
        $dir = Split-Path -Parent $to
        if (-not (Test-Path -LiteralPath $dir)) { New-Item -ItemType Directory -Force $dir | Out-Null }
        Copy-Item -LiteralPath $f.FullName -Destination $to -Force
        Say "  copied $rel"
    }
    foreach ($name in @('Music', 'Playlists', 'Games')) {
        $dir = "$drive\$name"
        if (-not (Test-Path -LiteralPath $dir)) { New-Item -ItemType Directory $dir | Out-Null; Say "  created $name folder" }
    }
    Good "SD card ready. Put your music anywhere on the card (Music\ is a good place),"
    Good "M3U playlists in Playlists\ and Game Boy games in Games\."
    Good "Eject the card (or unplug the player): the library updates by itself."
    return $true
}

# ---- menu -------------------------------------------------------------------
function Show-Menu {
    while ($true) {
        Write-Host ""
        Write-Host "  Aerogel for the Hidizs AP30" -ForegroundColor Cyan
        Write-Host "  ---------------------------"
        Write-Host "  1. Install or update Aerogel"
        Write-Host "  2. Restore stock firmware"
        Write-Host "  3. Set up the SD card (fonts, folders)"
        Write-Host "  4. Back up the player's firmware only"
        Write-Host "  5. Check what is installed"
        Write-Host "  6. Restore stock firmware (full rewrite, last resort)"
        Write-Host "  Q. Quit"
        $c = Read-Host "Choose"
        try {
            switch -Regex ($c) {
                '^1$' { Invoke-Install }
                '^2$' { Invoke-Restore }
                '^3$' { [void](Invoke-SdCard) }
                '^4$' { Invoke-Backup }
                '^5$' { Invoke-Check }
                '^6$' { $s = Pick-Stock (Read-Stocks); Invoke-RestoreFull (Slice $s.Bytes 0 ($FW1_SECTORS * 512)) "stock firmware v$($s.Ver)" }
                '^[qQ]$' { return }
            }
        } catch {
            if ("$_" -ne 'aerogel-stop') { Write-Host "Error: $_" -ForegroundColor Red }
        }
    }
}

try {
    switch ($Action) {
        'Menu'          { Show-Menu }
        'Install'       { Invoke-Install }
        'Restore'       { Invoke-Restore }
        'RestoreFull'   { $s = Pick-Stock (Read-Stocks); Invoke-RestoreFull (Slice $s.Bytes 0 ($FW1_SECTORS * 512)) "stock firmware v$($s.Ver)" }
        'RestoreBackup' {
            if (-not $BackupFile -or -not (Test-Path -LiteralPath $BackupFile)) { Fail "-BackupFile <ap30-fw1-*.bin> is needed" }
            $b = [IO.File]::ReadAllBytes((Resolve-Path -LiteralPath $BackupFile).Path)
            if ($b.Length -ne $FW1_SECTORS * 512) { Fail "$BackupFile is not a firmware backup made by this installer (wrong size)" }
            if (-not (Get-Ap30Header $b)) {
                if (-not $Force) {
                    Fail ("$BackupFile does not start with the header of any official AP30 firmware this installer " +
                          "knows, so it is not an AP30 firmware backup (use -Force to write it anyway).")
                }
                Warn "$BackupFile does not start with a known AP30 firmware header (-Force given)."
            }
            Invoke-RestoreFull $b "the backup $BackupFile"
        }
        'Backup'        { Invoke-Backup }
        'Check'         { Invoke-Check }
        'SdCard'        { [void](Invoke-SdCard) }
        'Image'         { Invoke-Image }
    }
} catch {
    if ("$_" -ne 'aerogel-stop') { Write-Host "Error: $_" -ForegroundColor Red }
    exit 1
}
