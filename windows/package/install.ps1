# DLSSNR-AMD Windows installer (run by install.bat)
#
#   install.bat                      a window asks for the game's exe, then for the route
#   install.bat <game exe or its folder> [optiscaler|reshade-feeder|reshade-feeder-dx9|reshade-feeder-vulkan|remove|logs]
#               [-Dll <nvngx_dlssnr.dll or its zip>] [-Model <network>] [-RenoDX on|off] [-Lumenite on|off] [-Gpu rdna4|rdna3]
#               [-OptiScalerDll <filename>]
# OptiScaler only: dxgi.dll (default), winmm.dll, version.dll, dbghelp.dll, d3d12.dll, wininet.dll or winhttp.dll.
#
# Unreal Engine games: the folder is <project>\Binaries\Win64 (the *-Shipping.exe), not the top folder with the launcher.
#
# Choose the starting network with -Model. Switch between available networks in NR Control,
# on ReShade's Add-ons page or with Ctrl+F11.
#   -Model CC_SMALL_FP8                   the default network of NVIDIA's 310.9.16 (default)
#   -Model CC_SMALL_FP8_OPTIMIZED         this project's network: CC_SMALL_FP8 made faster; its weights are made from
#                                         CC_SMALL_FP8's model at install; ACO Mode only. RDNA 3 / 3.5 levels: Quality
#                                         (default) / Performance / Ultra Performance ([CC_SMALL_FP8_OPTIMIZED] Layers in
#                                         dlssnr-amd.ini; a switch in game)
#   -Model CC_SILVER_AARDWOLD             the network of 310.8.0 (also preset 1 of 310.9.16)
#   -Model CC_SILVER_AARDWOLD_OPTIMIZED   this project's faster CC_SILVER_AARDWOLD; its weights are made from
#                                         CC_SILVER_AARDWOLD's model at install; ACO Mode only. RDNA 3 / 3.5 levels: Quality /
#                                         Balanced / Performance / Ultra Performance (default)
#                                         ([CC_SILVER_AARDWOLD_OPTIMIZED] Layers in dlssnr-amd.ini; a switch in game)
# Without -Model, press Enter for CC_SMALL_FP8 if present, otherwise CC_SILVER_AARDWOLD.
#
# ACO Mode is not a setting: the network always runs as machine code made in advance by the ACO compiler, loaded by
# the AMD driver. When the driver cannot take it, NR Control and dlssnr-amd.log say why and RDNA4 runs the network
# compiled by the AMD driver instead; RDNA3 and RDNA3.5 have no NR then.
#
# LumeniteFX (ReShade routes only, -Lumenite on|off [-LumeniteZip <zip>]; asked at install, Enter = off): motion vectors
# from LumeniteFX Kernel (by Afzaal (Kaidō), https://github.com/umar-afzaal/LumeniteFX, AGNYA licence). It is not in this
# package: the installer downloads the version this package was tested with (f80e98d) from its author's GitHub and keeps
# it in this package's lumenite\, so later installs do not download again; or -LumeniteZip gives a LumeniteFX zip you
# downloaded (Code > Download ZIP on its GitHub page). The files are copied unchanged. On ReShade's Add-ons page (Motion
# vectors) you can switch back to VORT.
#
# The processing of the picture before and after NR (the NR network itself is the same; asked at install, -RenoDX on|off):
#   -RenoDX on   the RenoDX style (default): processed the way RenoDX's DLSS5 add-on does it.
#   -RenoDX off  the wilsjo2 style: on the OptiScaler route the original processing of OptiScaler-NR (wilsjo2), ported;
#                on the ReShade routes OptiScaler-NR's (wilsjo2) settings and names ([DlssNr]), this route's own processing.
# Later NR Control (End in game) or ReShade's Add-ons page switches it. For stacking use Passes.
#
# The package carries no model: on the first install the user gives NVIDIA's nvngx_dlssnr.dll (310.9.16 or
# 310.8.0) or a zip that contains it, and model-tools\dlssnr_extract_model.exe makes the model files from it:
# from 310.9.16 CC_SILVER_AARDWOLD.bin (CC_SILVER_AARDWOLD, which 310.9.16 also holds) and CC_SMALL_FP8.bin (CC_SMALL_FP8), from
# 310.8.0 CC_SILVER_AARDWOLD.bin only. It only reads the weight data; the DLL is never loaded or run. The models are kept in
# the package's dlssnr-amd\, so later installs from this package need no DLL.
#
# Every file put into the game folder is listed in dlssnr-amd-install.txt; existing files it would
# overwrite are first moved to dlssnr-amd-backup\, and uninstall deletes ours and puts them back.
param([string]$Target = '', [string]$Route = '', [string]$Dll = '', [string]$Model = '',
      [string]$RenoDX = '', [string]$Lumenite = '', [string]$LumeniteZip = '', [switch]$Pause,
      [string]$UserDocuments = '', [switch]$Elevated, [ValidateSet('rdna4','rdna3')][string]$Gpu,
      [string]$OptiScalerDll)

$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$ManifestName = 'dlssnr-amd-install.txt'
$BackupName = 'dlssnr-amd-backup'

function Say([string]$text) { Write-Host $text }
# Re-run as administrator it is a separate window: pause before it closes so the result can be read.
function Finish([int]$code) { if ($Pause) { Read-Host 'Press Enter to close' | Out-Null }; exit $code }
function Fail([string]$text) { Write-Host $text -ForegroundColor Red; Finish 1 }

# ---- game folder -----------------------------------------------------------------------------
if (-not $Target) {
    Add-Type -AssemblyName System.Windows.Forms
    $dialog = New-Object System.Windows.Forms.OpenFileDialog
    $dialog.Title = "Choose the game's exe (the one that actually runs, not the launcher)"
    $dialog.Filter = 'Game program (*.exe)|*.exe'
    if ($dialog.ShowDialog() -ne [System.Windows.Forms.DialogResult]::OK) { Fail 'No game chosen.' }
    $Target = $dialog.FileName
}
$Target = $Target.Trim('"')
if (Test-Path -LiteralPath $Target -PathType Leaf) {
    $exe = (Resolve-Path -LiteralPath $Target).Path
    $game = Split-Path -Parent $exe
} elseif (Test-Path -LiteralPath $Target -PathType Container) {
    $game = (Resolve-Path -LiteralPath $Target).Path
    $exe = Get-ChildItem -LiteralPath $game -Filter *.exe | Select-Object -First 1 -ExpandProperty FullName
} else {
    Fail "Not found: $Target"
}
$manifest = Join-Path $game $ManifestName
$backup = Join-Path $game $BackupName

# The games this package is for: 64 (DLSSNR-AMD-Vulkan-Windows-...-x86_64.zip); build_package.sh writes 32 into the
# i686 package's copy (...-i686.zip, the 32-bit ReShade routes' files)
$PackageBits = 64
function Get-ExeBits([string]$path) {
    try {
        $b = [System.IO.File]::ReadAllBytes($path)
        $pe = [BitConverter]::ToInt32($b, 0x3C)
        switch ([BitConverter]::ToUInt16($b, $pe + 4)) { 0x8664 { return 64 } 0x14C { return 32 } }
    } catch { }
    return 0
}

# ---- choose the route ------------------------------------------------------------------------
$bits = Get-ExeBits $exe
if ($Route -notin @('remove', 'logs') -and $bits -eq 0) { Fail "Cannot determine the game's architecture: $exe" }
if (-not $Route) {
    Say ''
    Say "Game folder: $game"
    Say 'Choose a route:'
    if ($bits -eq 64) {
        Say '  1) optiscaler             the game has a DLSS, FSR or XeSS option (DX11 / DX12, OptiScaler)'
    }
    Say '  2) reshade-feeder         DX10/11 games (also native DX12 in 64-bit games; ReShade)'
    Say '  3) reshade-feeder-dx9     old DX9 games (ReShade)'
    Say '  4) reshade-feeder-vulkan  Vulkan games (ReShade)'
    Say '  5) Uninstall'
    Say '  6) Collect logs           when something goes wrong; the zip goes to the desktop'
    $pick = Read-Host '1-6'
    switch ($pick) {
        '1' { $Route = 'optiscaler' } '2' { $Route = 'reshade-feeder' } '3' { $Route = 'reshade-feeder-dx9' }
        '4' { $Route = 'reshade-feeder-vulkan' } '5' { $Route = 'remove' } '6' { $Route = 'logs' }
        default { Fail 'Invalid choice.' }
    }
}
if ('optiscaler', 'reshade-feeder', 'reshade-feeder-dx9', 'reshade-feeder-vulkan', 'remove', 'logs' -notcontains $Route) {
    Fail "Unknown route: $Route"
}
if ($bits -eq 32 -and $Route -eq 'optiscaler') { Fail '32-bit games use the reshade-feeder, reshade-feeder-dx9 or reshade-feeder-vulkan routes.' }
if ($Route -notin @('remove', 'logs') -and $bits -ne $PackageBits) {
    $other = if ($bits -eq 32) { 'i686' } else { 'x86_64' }
    Fail "This is the $PackageBits-bit package and the game is $bits-bit: install with the package ending in -$other.zip."
}
if ($Route -eq 'optiscaler' -and
    -not (Test-Path -LiteralPath (Join-Path $here 'optiscaler\release\OptiScaler.dll') -PathType Leaf)) {
    Fail 'The OptiScaler runtime is missing. Use the full DLSSNR-AMD-Vulkan-Windows-*-x86_64.zip package, not the RedOtter-dlssnr-* launcher update archive.'
}
$reshadeDll = "ReShade$bits.dll"
$addon = "dlssnr_amd.addon$bits"

if ($Route -eq 'optiscaler') {
    $names = @('dxgi.dll', 'winmm.dll', 'version.dll', 'dbghelp.dll', 'd3d12.dll', 'wininet.dll', 'winhttp.dll')
    if ($PSBoundParameters.ContainsKey('OptiScalerDll')) {
        $index = [Array]::IndexOf($names, $OptiScalerDll.ToLowerInvariant())
        if ($index -lt 0) { Fail "-OptiScalerDll takes one of $($names -join ' ')" }
        $OptiScalerDll = $names[$index]
    } else {
        $pick = '1'
        $nonInteractive = [Environment]::GetCommandLineArgs() -match '^-NonI(nteractive)?$'
        if (-not $nonInteractive -and -not [Console]::IsInputRedirected) {
            Say ''
            Say 'Choose a filename for OptiScaler'
            for ($i = 0; $i -lt $names.Count; $i++) { Say "  $($i+1)) $($names[$i])" }
            while ($true) {
                $pick = Read-Host 'Which one? [1-7, Enter = 1]'
                if ($null -eq $pick) { Finish 1 }
                if ($pick -eq '') { $pick = '1' }
                if ($pick -match '^[1-7]$') { break }
                Say 'Invalid choice.'
            }
        }
        $OptiScalerDll = $names[[int]$pick - 1]
    }
} elseif ($PSBoundParameters.ContainsKey('OptiScalerDll')) {
    Fail '-OptiScalerDll requires the optiscaler route.'
}

# ---- the network a game starts with (asked after the model files are known) -----------------------------------
$Networks = @('CC_SMALL_FP8', 'CC_SMALL_FP8_OPTIMIZED', 'CC_SILVER_AARDWOLD', 'CC_SILVER_AARDWOLD_OPTIMIZED')
if ($Model -and $Networks -notcontains $Model) {
    Fail "Unknown network: $Model (CC_SMALL_FP8, CC_SMALL_FP8_OPTIMIZED, CC_SILVER_AARDWOLD or CC_SILVER_AARDWOLD_OPTIMIZED)"
}
$haveInt4 = Test-Path -LiteralPath (Join-Path $here 'dlssnr-amd\CC_SMALL_FP8_OPTIMIZED-ultra') -PathType Container
# The runtime and the installer use the same PCI IDs. A display adapter is not
# necessarily the one the game uses, so only accept one unambiguous generation.
function Get-GameGpu {
    try {
        $ids = @{}
        foreach ($line in Get-Content -LiteralPath (Join-Path $here 'model-tools\gpu-ids.txt')) {
            if ($line -match '^([0-9a-f]{4}) (rdna[1-4])$') { $ids[$Matches[1]] = $Matches[2] }
        }
        $found = ''
        foreach ($adapter in Get-CimInstance -ClassName Win32_VideoController -ErrorAction Stop) {
            $id = $adapter.PNPDeviceID
            if (-not $id) { return }
            if ($id -notmatch '^PCI\\VEN_1002&') { continue }
            if ($id -notmatch '&DEV_([0-9a-f]{4})(?:&|\\|$)') { return }
            $arch = $ids[$Matches[1]]
            if (-not $arch) { return }
            if ($arch -in 'rdna1','rdna2') { continue }
            if ($found -and $found -ne $arch) { return }
            $found = $arch
        }
        return $found
    } catch { return }
}

function Select-GameGpu {
    Add-Type -AssemblyName System.Windows.Forms
    $form = New-Object System.Windows.Forms.Form
    try {
        $form.Text = 'DLSSNR-AMD'
        $form.StartPosition = 'CenterScreen'
        $form.FormBorderStyle = 'FixedDialog'
        $form.MaximizeBox = $form.MinimizeBox = $false
        $form.AutoSize = $true
        $form.AutoSizeMode = 'GrowAndShrink'
        $form.Padding = 12
        $panel = New-Object System.Windows.Forms.FlowLayoutPanel
        $panel.AutoSize = $true
        $panel.WrapContents = $false
        $panel.FlowDirection = 'TopDown'
        $label = New-Object System.Windows.Forms.Label
        $label.AutoSize = $true
        $label.Text = 'Which GPU will run the game?'
        $panel.Controls.Add($label)
        $buttons = New-Object System.Windows.Forms.FlowLayoutPanel
        $buttons.AutoSize = $true
        $buttons.WrapContents = $false
        foreach ($choice in @('RDNA 4','RDNA 3 / 3.5','Cancel')) {
            $button = New-Object System.Windows.Forms.Button
            $button.AutoSize = $true
            $button.Text = $choice
            $button.DialogResult = @{'RDNA 4'='Yes'; 'RDNA 3 / 3.5'='No'; 'Cancel'='Cancel'}[$choice]
            $buttons.Controls.Add($button)
        }
        $form.CancelButton = $button
        $panel.Controls.Add($buttons)
        $form.Controls.Add($panel)
        switch ($form.ShowDialog()) {
            'Yes' { return 'rdna4' }
            'No'  { return 'rdna3' }
        }
    } finally { $form.Dispose() }
}

if ($Route -notin 'remove','logs') {
    if (-not $Gpu) {
        $choice = Get-GameGpu
        if (-not $choice) {
            try { $choice = Select-GameGpu }
            catch { Fail "Cannot open the GPU dialog. Use -Gpu rdna4 or -Gpu rdna3. $($_.Exception.Message)" }
            if (-not $choice) { Finish 1 }
        }
        $Gpu = $choice
    }
    $rdna3 = $Gpu -eq 'rdna3'
    $smallData = Join-Path $here 'CC_SMALL_FP8_OPTIMIZED'
    $smallPack = 'dlssnr-amd\CC_SMALL_FP8_OPTIMIZED_RDNA4.bin'
    $silverData = Join-Path $here 'CC_SILVER_AARDWOLD_OPTIMIZED'
    $silverPack = 'dlssnr-amd\CC_SILVER_AARDWOLD_OPTIMIZED_RDNA4.bin'
    if ($rdna3) {
        $smallData = Join-Path $smallData 'rdna3'
        $smallPack = 'dlssnr-amd\CC_SMALL_FP8_OPTIMIZED.bin'
        $silverData = Join-Path $silverData 'rdna3'
        $silverPack = 'dlssnr-amd\CC_SILVER_AARDWOLD_OPTIMIZED.bin'
    }
    Say "CC_SILVER_AARDWOLD_OPTIMIZED ($Gpu)"
    $haveSmallFp8Optimized = Test-Path -LiteralPath (Join-Path $smallData 'CC_SMALL_FP8_OPTIMIZED.delta') -PathType Leaf
    $haveSilverAardwoldOptimized = Test-Path -LiteralPath (Join-Path $silverData 'CC_SILVER_AARDWOLD_OPTIMIZED.delta') -PathType Leaf
}

# ---- the processing before and after NR --------------------------------------------------------
if ($Route -ne 'remove' -and $Route -ne 'logs' -and -not $RenoDX) {
    Say ''
    Say 'The processing before and after NR (the NR network itself is the same):'
    Say '  1) RenoDX style: processed the way RenoDX''s DLSS5 add-on does it (default)'
    if ($Route -eq 'optiscaler') {
        Say '  2) wilsjo2 style: the original processing of OptiScaler-NR (wilsjo2), ported'
        Say 'In game NR Control (End) switches it at any time.'
    } else {
        Say '  2) wilsjo2 style: OptiScaler-NR''s (wilsjo2) settings and names ([DlssNr]), this route''s own processing'
        Say 'In game, ReShade''s Add-ons page switches it (after a game restart).'
    }
    $pick = Read-Host 'Which one? [1/2, Enter = 1]'
    $RenoDX = if ($pick -eq '2') { 'off' } else { 'on' }
}
if (-not $RenoDX) { $RenoDX = 'on' }
if ('on', 'off' -notcontains $RenoDX) { Fail "Unknown RenoDX choice: $RenoDX (on or off)" }

# ---- LumeniteFX (ReShade routes) -------------------------------------------------------------
if ($LumeniteZip -and -not $Lumenite) { $Lumenite = 'on' }
if ($Route -like 'reshade-feeder*' -and -not $Lumenite) {
    Say ''
    Say 'LumeniteFX (optional): motion vectors from LumeniteFX Kernel (by Afzaal (Kaidō), https://github.com/umar-afzaal/LumeniteFX).'
    Say '  LumeniteFX is not in this package; with y it is downloaded from its author''s GitHub (needs the internet) and installed unchanged.'
    Say '  y: install and use LumeniteFX. On ReShade''s Add-ons page (Motion vectors) you can switch back to VORT.'
    Say '  N: do not install it; the VORT in this package, as before.'
    $pick = Read-Host 'Install LumeniteFX? [y/N]'
    $Lumenite = if ($pick -eq 'y' -or $pick -eq 'Y') { 'on' } else { 'off' }
}
if (-not $Lumenite) { $Lumenite = 'off' }
if ('on', 'off' -notcontains $Lumenite) { Fail "Unknown LumeniteFX choice: $Lumenite (on or off)" }
if ($Lumenite -eq 'on' -and $Route -eq 'optiscaler') {
    Fail 'LumeniteFX is for the ReShade routes only (the OptiScaler route uses the game''s own motion vectors).'
}

# NR's folder in Documents for this game (the game's folder cannot be written - Game Pass, Program Files - NR keeps
# dlssnr-amd.ini, its log, NR Screenshots and its caches there: Documents\DLSSNR-AMD\<the exe's name>[ (2)..(9)], its
# game-folder.txt naming the game's folder, as dlssnr-amd.asi chooses it), when there is one; else $null.
function Get-NrDocumentsFolder {
    $docs = if ($UserDocuments) { $UserDocuments } else { [Environment]::GetFolderPath('MyDocuments') }
    if (-not $docs) { return @() }
    $want = $game.TrimEnd('\')
    $base = Join-Path $docs 'DLSSNR-AMD'
    $found = @()
    try {
        if (-not (Test-Path -LiteralPath $base -PathType Container)) { return @() }
        # every folder there whose game-folder.txt names this game's folder (whatever its name: each exe the game ran as,
        # a free slot " (2)" ...)
        foreach ($dir in @(Get-ChildItem -LiteralPath $base -Directory -Force)) {
            $mark = Join-Path $dir.FullName 'game-folder.txt'
            try {
                if (-not (Test-Path -LiteralPath $mark -PathType Leaf)) { continue }
                $named = ([System.IO.File]::ReadAllText($mark)).Trim().TrimEnd('\')
            } catch { continue }
            if ($named -ieq $want) { $found += $dir.FullName }
        }
    } catch { Say "Note: $base could not be read ($($_.Exception.Message))." }
    return $found
}
# The game's dlssnr-amd.ini written over each copy NR keeps in Documents (the game's folder cannot be written while it
# runs) - the file itself, where it is one; a copy that cannot be written is said and left.
function Set-NrDocumentsIni([string]$from) {
    foreach ($nrDocs in @(Get-NrDocumentsFolder)) {
        $to = Join-Path $nrDocs 'dlssnr-amd.ini'
        try {
            if (-not (Test-Path -LiteralPath $to -PathType Leaf) -or -not (Test-Path -LiteralPath $from -PathType Leaf)) { continue }
            [System.IO.File]::WriteAllBytes($to, [System.IO.File]::ReadAllBytes($from))
            Say "This game's folder cannot be written while it runs; NR's settings there were set again too: $to"
        } catch {
            Say "Note: NR's settings in Documents could not be set again ($($_.Exception.Message)); the game keeps using $to as it is."
        }
    }
}

# ---- games under Program Files need administrator rights -------------------------------------
if ($Route -ne 'logs') {
    $probe = Join-Path $game ('dlssnr-amd-write-test-' + [guid]::NewGuid().ToString('N'))
    try { [System.IO.File]::WriteAllText($probe, ''); Remove-Item -LiteralPath $probe -Force }
    catch {
        $me = [Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
        if ($me.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) { Fail "Cannot write to $game" }
        Say 'This folder needs administrator rights, asking for them...'
        # the chosen exe, not its folder: from a folder the first exe would be taken again (another bitness)
        $again = if ($exe) { $exe } else { $game }
        $elevationArgs = "-NoProfile -ExecutionPolicy Bypass -STA -File `"$PSCommandPath`" -Target `"$again`" -Route $Route -RenoDX $RenoDX -Pause"
        if ($Model) { $elevationArgs += " -Model $Model" }
        if ($Gpu) { $elevationArgs += " -Gpu $Gpu" }
        if ($Route -eq 'optiscaler') { $elevationArgs += " -OptiScalerDll $OptiScalerDll" }
        $elevationArgs += " -Lumenite $Lumenite"
        if ($LumeniteZip) { $elevationArgs += " -LumeniteZip `"$LumeniteZip`"" }
        if ($Dll) { $elevationArgs += " -Dll `"$Dll`"" }
        # the player's Documents (NR's folder there for a read-only game folder): an administrator account that
        # approves the request has Documents of its own. The administrator run leaves them alone; this run (the
        # player's) sets the settings there again after it, as the player.
        $elevationArgs += ' -Elevated'
        $docs = [Environment]::GetFolderPath('MyDocuments')
        if ($docs) { $elevationArgs += " -UserDocuments `"$($docs.TrimEnd('\'))`"" }
        $p = Start-Process powershell -Verb RunAs -ArgumentList $elevationArgs -PassThru -Wait
        if ($p.ExitCode -eq 0 -and $Route -ne 'remove') { Set-NrDocumentsIni (Join-Path $game 'dlssnr-amd.ini') }
        exit $p.ExitCode
    }
}

# ---- installation record ---------------------------------------------------------------------
function Record([string]$line) { Add-Content -LiteralPath $manifest -Value $line -Encoding UTF8 }

# A target that exists and was not installed by us: move it to the backup folder, put back on uninstall.
function Save-Existing([string]$rel) {
    $dst = Join-Path $game $rel
    if (-not (Test-Path -LiteralPath $dst)) { return }
    $keep = Join-Path $backup $rel
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $keep) | Out-Null
    Move-Item -LiteralPath $dst -Destination $keep -Force
    Record "B $rel"
}
function Put-File([string]$src, [string]$rel) {
    Save-Existing $rel
    Copy-Item -LiteralPath $src -Destination (Join-Path $game $rel) -Force
    Unblock-File -LiteralPath (Join-Path $game $rel) -ErrorAction SilentlyContinue
    Record "F $rel"
}
function Put-Tree([string]$src, [string]$rel) {
    Save-Existing $rel
    Copy-Item -LiteralPath $src -Destination (Join-Path $game $rel) -Recurse -Force
    Get-ChildItem -LiteralPath (Join-Path $game $rel) -Recurse -File | Unblock-File -ErrorAction SilentlyContinue
    Record "D $rel"
}
# A folder others put files into too (OptiScaler\: other OptiScaler plugins in OptiScaler\plugins, e.g. OpenRR's
# openrr-amd.asi): its files one by one, each recorded (and each existing one moved aside); the folders made for them
# recorded too, removed on uninstall only when nothing else is left in them.
function Put-Dir([string]$rel) {
    $path = Join-Path $game $rel
    if (Test-Path -LiteralPath $path -PathType Container) { return }
    $parent = Split-Path -Parent $rel
    if ($parent) { Put-Dir $parent }
    New-Item -ItemType Directory -Force -Path $path | Out-Null
    Record "M $rel"
}
function Put-Files([string]$src, [string]$rel) {
    Put-Dir $rel
    foreach ($item in Get-ChildItem -LiteralPath $src -Force) {
        $sub = Join-Path $rel $item.Name
        if ($item.PSIsContainer) { Put-Files $item.FullName $sub } else { Put-File $item.FullName $sub }
    }
}


# A file, or a folder with all in it - a link or junction in it removed as a link, never gone through (plain .NET
# entry enumeration rather than Directory.Delete($path, $true), which fails on ReadOnly files in Windows PowerShell 5.1,
# and rather than Remove-Item -Recurse / Get-ChildItem -Recurse, which may follow a junction).
function Remove-Path([string]$path) {
    if ([string]::IsNullOrEmpty($path)) { return }
    try { $attr = [System.IO.File]::GetAttributes($path) }
    catch [System.IO.FileNotFoundException], [System.IO.DirectoryNotFoundException] { return }
    $isDir = ($attr -band [System.IO.FileAttributes]::Directory) -ne 0
    if (($attr -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
        if ($isDir) { [System.IO.Directory]::Delete($path, $false) }
        else { [System.IO.File]::Delete($path) }
        return
    }
    if (($attr -band [System.IO.FileAttributes]::ReadOnly) -ne 0) {
        [System.IO.File]::SetAttributes($path, ($attr -band (-bnot [System.IO.FileAttributes]::ReadOnly)))
    }
    if ($isDir) {
        foreach ($entry in [System.IO.Directory]::GetFileSystemEntries($path)) { Remove-Path $entry }
        [System.IO.Directory]::Delete($path, $false)
    } else {
        [System.IO.File]::Delete($path)
    }
}
# Put a moved-aside file or folder back. A folder whose place has files again (another plugin put into OptiScaler\plugins
# while ours was installed) is merged back file by file; a file already there again stays, its saved copy stays in the
# backup folder (named at the end) unless it is the same file.
function Restore-Saved([string]$keep, [string]$path) {
    if (-not (Test-Path -LiteralPath $path)) { Move-Item -LiteralPath $keep -Destination $path -Force; return }
    if ((Test-Path -LiteralPath $keep -PathType Leaf) -and (Test-Path -LiteralPath $path -PathType Leaf)) {
        if ((Get-FileHash -LiteralPath $keep).Hash -eq (Get-FileHash -LiteralPath $path).Hash) { Remove-Item -LiteralPath $keep -Force }
        return
    }
    if (-not ((Test-Path -LiteralPath $keep -PathType Container) -and (Test-Path -LiteralPath $path -PathType Container))) { return }
    foreach ($item in @(Get-ChildItem -LiteralPath $keep -Force)) { Restore-Saved $item.FullName (Join-Path $path $item.Name) }
    if (@(Get-ChildItem -LiteralPath $keep -Force).Count -eq 0) { Remove-Item -LiteralPath $keep -Force }
}
# OptiScaler\ recorded as one folder (packages up to 0.1.0): only what those packages put there is removed - OptiScaler's
# files by the names this package's OptiScaler has, its licences, our plugin - and folders left empty; anything else
# (other plugins, a provider of one's own in OptiScaler\custom) stays.
function Remove-OldOptiScalerDir([string]$path) {
    if (-not (Test-Path -LiteralPath $path -PathType Container)) { return }
    $rel = Join-Path $here 'optiscaler\release'
    $ours = New-Object System.Collections.Generic.List[string]
    $from = Join-Path $rel 'OptiScaler'
    if (Test-Path -LiteralPath $from) {
        foreach ($f in Get-ChildItem -LiteralPath $from -Recurse -File -Force) { $ours.Add($f.FullName.Substring($from.Length).TrimStart('\', '/')) }
    }
    $lic = Join-Path $rel 'Licenses'
    if (Test-Path -LiteralPath $lic) {
        foreach ($f in Get-ChildItem -LiteralPath $lic -Recurse -File -Force) { $ours.Add((Join-Path 'Licenses' $f.FullName.Substring($lic.Length).TrimStart('\', '/'))) }
    }
    foreach ($f in 'Licenses\OptiScaler_LICENSE.txt', 'Licenses\OptiScaler_SOURCE.txt', 'plugins\dlssnr-amd.asi') { $ours.Add($f) }
    foreach ($f in $ours) {
        $p = Join-Path $path $f
        if (Test-Path -LiteralPath $p -PathType Leaf) { Remove-Item -LiteralPath $p -Force }
    }
    Remove-EmptyDirs $path
    if (Test-Path -LiteralPath $path) {
        Say "Kept what is left in ${path}: this package did not put it there (other plugins, files of one's own)."
    }
}
# The empty folders under (and of) $path removed, deepest first; a link or junction is an entry, never entered or removed.
function Remove-EmptyDirs([string]$path) {
    if ([string]::IsNullOrEmpty($path)) { return }
    try { $attr = [System.IO.File]::GetAttributes($path) }
    catch [System.IO.FileNotFoundException], [System.IO.DirectoryNotFoundException] { return }
    if (($attr -band [System.IO.FileAttributes]::Directory) -eq 0) { return }
    if (($attr -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) { return }
    foreach ($entry in [System.IO.Directory]::GetDirectories($path)) { Remove-EmptyDirs $entry }
    if ([System.IO.Directory]::GetFileSystemEntries($path).Length -eq 0) {
        if (($attr -band [System.IO.FileAttributes]::ReadOnly) -ne 0) {
            [System.IO.File]::SetAttributes($path, ($attr -band (-bnot [System.IO.FileAttributes]::ReadOnly)))
        }
        [System.IO.Directory]::Delete($path, $false)
    }
}

function Remove-Installed {
    if (-not (Test-Path -LiteralPath $manifest)) { Say 'No installation record found, nothing to uninstall.'; return }
    $lines = @(Get-Content -LiteralPath $manifest -Encoding UTF8)
    [array]::Reverse($lines)
    # A path whose saved original is no longer in the backup folder holds that original again (an uninstall that stopped
    # half way - a file in use - and is run again): it is left, never removed as this installation's file.
    $back = @{}
    foreach ($line in $lines) {
        $line = $line.TrimStart([char]0xFEFF)
        if ($line.Length -ge 3 -and $line.Substring(0, 1) -eq 'B' -and -not (Test-Path -LiteralPath (Join-Path $backup $line.Substring(2)))) {
            $back[$line.Substring(2).ToLowerInvariant()] = 1
        }
    }
    foreach ($line in $lines) {
        $line = $line.TrimStart([char]0xFEFF)
        if ($line.Length -lt 3) { continue }
        $kind = $line.Substring(0, 1); $rel = $line.Substring(2)
        if ($rel -match '(^|[\\/])\.\.([\\/]|$)' -or [System.IO.Path]::IsPathRooted($rel)) { Say "Skipping suspicious entry: $rel"; continue }
        $path = Join-Path $game $rel
        if ($kind -ne 'B' -and $back.ContainsKey($rel.ToLowerInvariant())) { continue }
        switch ($kind) {
            'D' {
                # OptiScaler\ as one entry (packages up to 0.1.0): everything in it was ours except other plugins put
                # into OptiScaler\plugins after the install - those stay
                if ($rel -ieq 'OptiScaler') { Remove-OldOptiScalerDir $path }
                else { Remove-Path $path }
            }
            { 'F', 'L' -contains $_ } { Remove-Path $path }
            'M' {
                if ((Test-Path -LiteralPath $path -PathType Container) -and
                    @(Get-ChildItem -LiteralPath $path -Force).Count -eq 0) { Remove-Item -LiteralPath $path -Force }
            }
            'B' {
                $keep = Join-Path $backup $rel
                if (Test-Path -LiteralPath $keep) { Restore-Saved $keep $path }
            }
        }
    }
    if (Test-Path -LiteralPath $manifest) { Remove-Item -LiteralPath $manifest -Force }
    Remove-EmptyDirs $backup
    if (Test-Path -LiteralPath $backup) { Say "Note: files in $backup were not put back; please check them by hand." }
    Say "Uninstalled from $game."
    foreach ($nrDocs in @(Get-NrDocumentsFolder)) { Say "NR's files of this game in Documents are kept (settings, log, NR Screenshots): $nrDocs" }
}

# Files the game creates while running; removed on uninstall as well.
# A file of such a name already in the game folder (not this installation's - an earlier one was removed first; another
# OptiScaler's log, a dlssnr-amd.ini put there by hand) is moved aside first, as every file the installation replaces;
# -Ours: the file is the one this run has just written (moved aside before it was written).
function Record-Logs([string[]]$names, [switch]$Ours) {
    foreach ($n in $names) {
        if (-not $Ours) { Save-Existing $n }
        Record "L $n"
    }
}

# ---- collect logs ----------------------------------------------------------------------------
if ($Route -eq 'logs') {
    $stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
    $tmp = Join-Path $env:TEMP "dlssnr-amd-logs-$stamp"
    New-Item -ItemType Directory -Force -Path $tmp | Out-Null
    $patterns = 'dlssnr-amd.log', 'dlssnr-amd.ini', $ManifestName, 'OptiScaler.log', 'OptiScaler.ini',
                'ReShade.log', 'ReShade.ini', 'ReShadePreset.ini', '*_dxgi.log', '*_d3d11.log', '*_d3d9.log',
                '*_d3d12.log', 'vkd3d-proton.log', 'dlssnr-amd-crash.dmp'
    foreach ($p in $patterns) {
        Get-ChildItem -LiteralPath $game -Filter $p -File -ErrorAction SilentlyContinue | Copy-Item -Destination $tmp
    }
    # NR's folder in Documents (the game's folder could not be written): its log, settings and crash dump too
    # (each of the game's folders there - one per exe it ran as - under its own name)
    $nrDocsAll = @(Get-NrDocumentsFolder)
    foreach ($nrDocs in $nrDocsAll) {
        $inDocs = Join-Path (Join-Path $tmp 'documents-folder') (Split-Path -Leaf $nrDocs)
        New-Item -ItemType Directory -Force -Path $inDocs | Out-Null
        foreach ($p in 'dlssnr-amd.log', 'dlssnr-amd.ini', 'dlssnr-amd-crash.dmp', 'game-folder.txt') {
            Get-ChildItem -LiteralPath $nrDocs -Filter $p -File -ErrorAction SilentlyContinue | Copy-Item -Destination $inDocs
        }
    }
    $info = @("game: $game", "exe: $exe", "exe bits: $(Get-ExeBits $exe)", "package: $here", "NR's folders in Documents: $(if ($nrDocsAll.Count) { $nrDocsAll -join '; ' } else { 'none' })", '')
    $info += Get-CimInstance Win32_VideoController | ForEach-Object { "GPU: $($_.Name) driver $($_.DriverVersion) ($($_.DriverDate))" }
    $info += Get-CimInstance Win32_OperatingSystem | ForEach-Object { "OS: $($_.Caption) $($_.Version)" }
    $cs = Get-CimInstance Win32_ComputerSystem
    $os = Get-CimInstance Win32_OperatingSystem
    $info += "RAM: $([math]::Round($cs.TotalPhysicalMemory / 1GB, 1)) GB; commit limit now $([math]::Round($os.TotalVirtualMemorySize / 1MB, 1)) GB, free $([math]::Round($os.FreeVirtualMemory / 1MB, 1)) GB"
    $info += "page file: $(if ($cs.AutomaticManagedPagefile) { 'system managed' } else { 'set by hand' })"
    $info += Get-CimInstance Win32_PageFileUsage | ForEach-Object { "page file $($_.Name): $($_.AllocatedBaseSize) MB now, peak use $($_.PeakUsage) MB" }
    $info += Get-CimInstance Win32_PageFileSetting | ForEach-Object { "page file setting $($_.Name): initial $($_.InitialSize) MB, maximum $($_.MaximumSize) MB" }
    $info += ''
    $info += Get-ChildItem -LiteralPath $game | ForEach-Object { '{0,12} {1}' -f $_.Length, $_.Name }
    $info | Set-Content -LiteralPath (Join-Path $tmp 'system.txt') -Encoding UTF8

    # The last two days of graphics driver events (driver stopped responding and recovered = 4101) and game crashes.
    $since = (Get-Date).AddDays(-2)
    $events = @()
    try {
        # Every error and warning in the System log (a driver reset is not always logged as 4101).
        $events += Get-WinEvent -FilterHashtable @{ LogName = 'System'; StartTime = $since; Level = 1, 2, 3 } -MaxEvents 300 -ErrorAction Stop
    } catch { }
    try {
        $events += Get-WinEvent -FilterHashtable @{ LogName = 'Application'; StartTime = $since; Id = 1000, 1001, 1002 } -ErrorAction Stop |
            Where-Object { $_.Message -match [regex]::Escape([System.IO.Path]::GetFileName($exe)) -or $_.Message -match 'LiveKernelEvent' }
    } catch { }
    $events | Sort-Object TimeCreated | ForEach-Object {
        "[$($_.TimeCreated.ToString('yyyy-MM-dd HH:mm:ss'))] $($_.LogName) $($_.ProviderName) id=$($_.Id)`r`n$($_.Message)`r`n"
    } | Set-Content -LiteralPath (Join-Path $tmp 'events.txt') -Encoding UTF8

    # File permissions: for finding out why ReShade says it cannot save its settings.
    $perm = @("user: $([Security.Principal.WindowsIdentity]::GetCurrent().Name)",
              "admin: $(([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator))", '')
    foreach ($name in '.', 'ReShade.ini', 'ReShadePreset.ini', 'dlssnr-amd.ini') {
        $path = Join-Path $game $name
        if (-not (Test-Path -LiteralPath $path)) { continue }
        $item = Get-Item -LiteralPath $path -Force
        $perm += "== $name  attributes: $($item.Attributes)"
        $perm += (& icacls.exe $path 2>&1 | Out-String)
    }
    $perm | Set-Content -LiteralPath (Join-Path $tmp 'permissions.txt') -Encoding UTF8
    $zip = Join-Path ([Environment]::GetFolderPath('Desktop')) "dlssnr-amd-logs-$stamp.zip"
    Compress-Archive -Path (Join-Path $tmp '*') -DestinationPath $zip -Force
    Remove-Item -LiteralPath $tmp -Recurse -Force
    Say "Logs packed: $zip"
    Finish 0
}

if ($Route -eq 'remove') { Remove-Installed; Finish 0 }
# Files in dlssnr-amd-backup\ that the installation record does not name (an earlier uninstall could not put them back):
# an install would move the game's files of those names there too, over them - stopped before anything is changed.
if (Test-Path -LiteralPath $backup) {
    $named = @()
    if (Test-Path -LiteralPath $manifest) {
        foreach ($line in @(Get-Content -LiteralPath $manifest -Encoding UTF8)) {
            $line = $line.TrimStart([char]0xFEFF)
            if ($line.Length -ge 3 -and $line.Substring(0, 1) -eq 'B') { $named += (Join-Path $backup $line.Substring(2)).ToLowerInvariant() }
        }
    }
    foreach ($item in @(Get-ChildItem -LiteralPath $backup -Recurse -Force)) {
        if ($item.PSIsContainer -and -not ($item.Attributes -band [System.IO.FileAttributes]::ReparsePoint)) { continue }
        $at = $item.FullName.ToLowerInvariant()
        if (-not ($named | Where-Object { $at -eq $_ -or $at.StartsWith($_ + '\') -or $at.StartsWith($_ + '/') })) {
            Fail "$backup holds files an earlier uninstall did not put back ($($item.FullName)). Put them where they belong (or delete them), then install again."
        }
    }
}

# ---- LumeniteFX Kernel (the ReShade routes' optional motion vectors) -------------------------------------------------
# Nothing of LumeniteFX is in this package (its AGNYA licence allows propagation only through its author's links), and
# nothing of it is changed: the files are copied as they are in the zip - Shaders/lumenite_Kernel.fx, the
# Shaders/include/*.fxh it uses, Textures/*, and its licence and notice; its other effects are left out, since ReShade
# compiles every effect it finds. The check is of the interface, not of the version: lumenite_Kernel.fx with technique
# Lumenite_Kernel, every file it includes, and the flow textures DLSS5_Feed.fx reads declared as DLSS5_Feed.fx declares
# them. The add-on checks the rest in the game.
$LumeniteCommit = 'f80e98d716ad72e12af6f7baa727bcfeb4be5094'   # the version this package was tested with
function Strip-Comments([string]$text) {
    $text = [regex]::Replace($text, '/\*.*?\*/', ' ', [System.Text.RegularExpressions.RegexOptions]::Singleline)
    return [regex]::Replace($text, '//[^\n]*', '')
}
function Normal-Text([string]$text) { return [regex]::Replace($text, '\s+', '') }
# A zip's comment (GitHub writes the commit there), from its end-of-central-directory record.
function Get-ZipComment([string]$path) {
    $bytes = [System.IO.File]::ReadAllBytes($path)
    for ($i = $bytes.Length - 22; $i -ge [Math]::Max(0, $bytes.Length - 65557); $i--) {
        if ($bytes[$i] -eq 0x50 -and $bytes[$i + 1] -eq 0x4B -and $bytes[$i + 2] -eq 0x05 -and $bytes[$i + 3] -eq 0x06) {
            $n = [BitConverter]::ToUInt16($bytes, $i + 20)
            if ($i + 22 + $n -le $bytes.Length) { return [System.Text.Encoding]::ASCII.GetString($bytes, $i + 22, $n).Trim() }
        }
    }
    return ''
}
# The zip's files below the repository's top folder: @{ 'Shaders/lumenite_Kernel.fx' = <entry>; ... }. Throws with the
# reason when the zip cannot be used.
function Read-Lumenite([string]$zipPath, [string]$feedPath) {
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    try { $zip = [System.IO.Compression.ZipFile]::OpenRead($zipPath) }
    catch { throw "$zipPath is not a zip that can be opened: $($_.Exception.Message)" }
    $found = @{}
    foreach ($e in $zip.Entries) {
        if ($e.FullName.EndsWith('/') -or $e.FullName.EndsWith('\')) { continue }
        $name = $e.FullName.Replace('\', '/')
        $m = [regex]::Match($name, '(?:^|/)((?:Shaders|Textures)/.+|LICENSE\.md|NOTICE)$')
        if ($m.Success -and -not $name.Substring(0, $m.Groups[1].Index).TrimEnd('/').Contains('/') -and
            -not $found.ContainsKey($m.Groups[1].Value)) { $found[$m.Groups[1].Value] = $e }
    }
    $read = { param($entry) $s = New-Object System.IO.StreamReader($entry.Open(), [System.Text.Encoding]::UTF8); try { $s.ReadToEnd() } finally { $s.Close() } }
    try {
        if (-not $found.ContainsKey('Shaders/lumenite_Kernel.fx')) { throw 'the zip has no Shaders/lumenite_Kernel.fx (not a LumeniteFX zip?)' }
        $kernel = Strip-Comments (& $read $found['Shaders/lumenite_Kernel.fx'])
        if ($kernel -cnotmatch '\btechnique\s+Lumenite_Kernel\b') {
            throw 'lumenite_Kernel.fx has no technique Lumenite_Kernel (this LumeniteFX version does not work with this package)'
        }
        foreach ($inc in [regex]::Matches($kernel, '#\s*include\s+"([^"]+)"')) {
            $name = $inc.Groups[1].Value.TrimStart('.', '/')
            if ('ReShade.fxh', 'ReShadeUI.fxh' -contains $name) { continue }   # ReShade's own headers, in the package
            if (-not $found.ContainsKey("Shaders/$name")) { throw "$name, included by lumenite_Kernel.fx, is not in the zip" }
        }
        # The textures DLSS5_Feed.fx re-declares for provider 3 (LumeniteFX Kernel) must be declared the same way.
        $feed = [System.IO.File]::ReadAllText($feedPath)
        $part = [regex]::Match($feed, '#elif\s+DLSS5_MV_PROVIDER\s*==\s*3\b(.*?)#elif', [System.Text.RegularExpressions.RegexOptions]::Singleline)
        if (-not $part.Success) { throw "$feedPath has no DLSS5_MV_PROVIDER == 3 part" }
        $wanted = @([regex]::Matches((Strip-Comments $part.Groups[1].Value), 'texture2D\s+\w+\s*\{[^}]*\}\s*;') | ForEach-Object { $_.Value })
        if ($wanted.Count -eq 0 -or -not $part.Groups[1].Value.Contains('namespace Kernel')) { throw "the LumeniteFX part of $feedPath is not as expected" }
        if ($kernel -cnotmatch '\bnamespace\s+Kernel\b') {
            throw 'lumenite_Kernel.fx has no namespace Kernel (this LumeniteFX version does not work with this package)'
        }
        $flat = Normal-Text $kernel
        foreach ($decl in $wanted) {
            if (-not $flat.Contains((Normal-Text $decl))) {
                throw "$(($decl -split '\s+')[1]) in lumenite_Kernel.fx differs from what DLSS5_Feed.fx reads (this LumeniteFX version does not work with this package)"
            }
        }
    } catch { $zip.Dispose(); throw }
    return @{ zip = $zip; found = $found }
}
# Into <dest> (a reshade-shaders folder): what lumenite_Kernel.fx needs, unchanged.
function Install-Lumenite($lum, [string]$dest) {
    $picked = @{ 'Shaders/lumenite_Kernel.fx' = 'Shaders\lumenite_Kernel.fx' }
    foreach ($name in $lum.found.Keys) {
        $parts = $name.Split('/')
        if ($name.StartsWith('Shaders/include/') -and $name.EndsWith('.fxh') -and $parts.Count -eq 3) { $picked[$name] = "Shaders\include\$($parts[2])" }
        elseif ($name.StartsWith('Textures/') -and $parts.Count -eq 2) { $picked[$name] = "Textures\$($parts[1])" }
    }
    if ($lum.found.ContainsKey('LICENSE.md')) { $picked['LICENSE.md'] = 'Shaders\LumeniteFX-LICENSE.md' }
    if ($lum.found.ContainsKey('NOTICE')) { $picked['NOTICE'] = 'Shaders\LumeniteFX-NOTICE.txt' }
    try {
        foreach ($name in $picked.Keys) {
            $out = Join-Path $dest $picked[$name]
            New-Item -ItemType Directory -Force -Path (Split-Path -Parent $out) | Out-Null
            $in = $lum.found[$name].Open()
            try { $f = [System.IO.File]::Create($out); try { $in.CopyTo($f) } finally { $f.Close() } } finally { $in.Close() }
        }
    } finally { $lum.zip.Dispose() }
    return $picked.Count
}

# ---- install ---------------------------------------------------------------------------------
# ---- model -----------------------------------------------------------------------------------
# The package's models, or ones extracted now from the user's nvngx_dlssnr.dll; checked by SHA256.
# CC_SILVER_AARDWOLD.bin = CC_SILVER_AARDWOLD (310.8.0, also preset 1 of 310.9.16), CC_SMALL_FP8.bin = CC_SMALL_FP8 (310.9.16's default).
$ModelSha = '2B41C888CF4155B8958C665BA64018AB0BD25C85FC71A2B6DB86D0D04D1F7FBD'
$SmallFp8Sha = '7E966E2639DBEC6596AA0BAC3B8761137D2C40CA8CB4ACA30DF7CA10043C6E33'
function Test-Sha([string]$path, [string]$sha) {
    (Test-Path -LiteralPath $path -PathType Leaf) -and (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash -eq $sha
}
$modelPath = Join-Path $here 'dlssnr-amd\CC_SILVER_AARDWOLD.bin'
$smallFp8Path = Join-Path $here 'dlssnr-amd\CC_SMALL_FP8.bin'
$modelFrom = $modelPath; $smallFp8From = $smallFp8Path
if (($Dll -and -not ((Test-Sha $modelPath $ModelSha) -and (Test-Sha $smallFp8Path $SmallFp8Sha))) -or -not (Test-Path -LiteralPath $modelPath)) {
    if (-not $Dll) {
        Say ''
        Say 'The package has no model. The first install needs NVIDIA''s nvngx_dlssnr.dll (310.9.16 - both models - or 310.8.0), or a zip that contains it.'
        Say 'Only its weight data is read; it is never loaded or run. The models are kept in this package, so later installs do not ask again.'
        Add-Type -AssemblyName System.Windows.Forms
        $dialog = New-Object System.Windows.Forms.OpenFileDialog
        $dialog.Title = 'Choose nvngx_dlssnr.dll (310.9.16 or 310.8.0) or a zip that contains it'
        $dialog.Filter = 'nvngx_dlssnr.dll or zip (*.dll;*.zip)|*.dll;*.zip'
        if ($dialog.ShowDialog() -ne [System.Windows.Forms.DialogResult]::OK) { Fail 'No nvngx_dlssnr.dll chosen; cannot install.' }
        $Dll = $dialog.FileName
    }
    $Dll = $Dll.Trim('"')
    if (-not (Test-Path -LiteralPath $Dll -PathType Leaf)) { Fail "Not found: $Dll" }
    $work = Join-Path $env:TEMP ("dlssnr-amd-model-" + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path $work | Out-Null
    try {
        $src = (Resolve-Path -LiteralPath $Dll).Path
        if ([System.IO.Path]::GetExtension($src) -ieq '.zip') {
            Say 'Unpacking the zip ...'
            Expand-Archive -LiteralPath $src -DestinationPath (Join-Path $work 'zip') -Force
            $found = @(Get-ChildItem -LiteralPath (Join-Path $work 'zip') -Recurse -File -Filter 'nvngx_dlssnr.dll')
            if ($found.Count -ne 1) { Fail "The zip should hold exactly one nvngx_dlssnr.dll; found $($found.Count)." }
            $src = $found[0].FullName
        }
        Say 'Extracting the model ...'
        $out = Join-Path $work 'out'
        New-Item -ItemType Directory -Path $out | Out-Null
        & (Join-Path $here 'model-tools\dlssnr_extract_model.exe') $src $out
        $tmpModel = Join-Path $out 'CC_SILVER_AARDWOLD.bin'; $tmpSmallFp8 = Join-Path $out 'CC_SMALL_FP8.bin'
        if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $tmpModel)) { Fail 'Extracting the model failed (see above).' }
        if (-not (Test-Sha $tmpModel $ModelSha)) { Fail 'The extracted model has the wrong checksum; nothing was installed.' }
        $pairs = @(,@($tmpModel, $modelPath))
        if (Test-Path -LiteralPath $tmpSmallFp8) {
            if (-not (Test-Sha $tmpSmallFp8 $SmallFp8Sha)) { Fail 'The extracted CC_SMALL_FP8 model has the wrong checksum; nothing was installed.' }
            $pairs += ,@($tmpSmallFp8, $smallFp8Path)
        }
        try {
            foreach ($p in $pairs) { Copy-Item -LiteralPath $p[0] -Destination $p[1] -Force }
            Say "The model is kept in $(Join-Path $here 'dlssnr-amd'); later installs from this package need no DLL."
        } catch {
            # The package folder is not writable: install from temporary copies; the next install asks again.
            foreach ($p in $pairs) { Remove-Item -LiteralPath $p[1] -Force -ErrorAction SilentlyContinue }
            $modelFrom = Join-Path $env:TEMP 'dlssnr-amd-model.bin'
            Copy-Item -LiteralPath $tmpModel -Destination $modelFrom -Force
            if (Test-Path -LiteralPath $tmpSmallFp8) {
                $smallFp8From = Join-Path $env:TEMP 'dlssnr-amd-CC_SMALL_FP8.bin'
                Copy-Item -LiteralPath $tmpSmallFp8 -Destination $smallFp8From -Force
            }
            Say 'Note: the model could not be kept in the package folder (not writable?); the next install needs the DLL again.'
        }
    } finally {
        Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
    }
}
if (-not (Test-Sha $modelFrom $ModelSha)) {
    Fail "$modelFrom is damaged or not this version's model. Delete it and install again with nvngx_dlssnr.dll."
}
if ((Test-Path -LiteralPath $smallFp8Path) -and -not (Test-Sha $smallFp8Path $SmallFp8Sha)) {
    Fail "$smallFp8Path is damaged or not this version's model. Delete it or install again with nvngx_dlssnr.dll."
}
$haveSmallFp8 = Test-Sha $smallFp8From $SmallFp8Sha
if (-not $haveSmallFp8) {
    Say 'Note: the package has no model for CC_SMALL_FP8 (CC_SMALL_FP8.bin, in the 310.9.16 nvngx_dlssnr.dll); it is greyed out in game.'
    Say 'To add it, install again with -Dll pointing at the 310.9.16 nvngx_dlssnr.dll or its zip.'
}
# The starting network sets [Network] Model in dlssnr-amd.ini.
if (-not $Model) {
    $default = if ($haveSmallFp8) { 1 } else { 3 }
    Say ''
    Say 'You can switch between the available networks in game using NR Control, ReShade''s Add-ons page or Ctrl+F11.'
    Say 'Choose only the one a game starts with:'
    if ($haveSmallFp8) { Say '  1) CC_SMALL_FP8                    the default network of 310.9.16 (default)' }
    else { Say '  1) CC_SMALL_FP8                    not available: needs the 310.9.16 nvngx_dlssnr.dll (install again with -Dll)' }
    if (-not $haveSmallFp8) { Say '  2) CC_SMALL_FP8_OPTIMIZED          not available: needs the 310.9.16 nvngx_dlssnr.dll (install again with -Dll)' }
    elseif (-not $haveSmallFp8Optimized) { Say '  2) CC_SMALL_FP8_OPTIMIZED          not available: this package does not have it' }
    else { Say '  2) CC_SMALL_FP8_OPTIMIZED          this project''s network: 1) made faster' }
    Say '  3) CC_SILVER_AARDWOLD              the network of 310.8.0 (also preset 1 of 310.9.16)'
    if ($haveSilverAardwoldOptimized) { Say '  4) CC_SILVER_AARDWOLD_OPTIMIZED    this project''s network: 3) made faster' }
    else { Say '  4) CC_SILVER_AARDWOLD_OPTIMIZED    not available: this package does not have it' }
    Say 'Later: [Network] Model in dlssnr-amd.ini.'
    $pick = Read-Host "Start with which one? [1/2/3/4, Enter = $default]"
    if ($pick -eq '') { $pick = "$default" }
    switch ($pick) {
        '1' { $Model = 'CC_SMALL_FP8' } '2' { $Model = 'CC_SMALL_FP8_OPTIMIZED' } '3' { $Model = 'CC_SILVER_AARDWOLD' }
        '4' { $Model = 'CC_SILVER_AARDWOLD_OPTIMIZED' }
        default { Say "Invalid choice, using $default."; $Model = $Networks[$default - 1] }
    }
}
if (($Model -eq 'CC_SMALL_FP8' -or $Model -eq 'CC_SMALL_FP8_OPTIMIZED') -and -not $haveSmallFp8) {
    Fail "$Model requires CC_SMALL_FP8.bin."
}
if ($Model -eq 'CC_SILVER_AARDWOLD_OPTIMIZED' -and -not $haveSilverAardwoldOptimized) {
    Fail 'This package has no CC_SILVER_AARDWOLD_OPTIMIZED.'
}
# CC_SMALL_FP8_OPTIMIZED's weights are not in the package: made here from CC_SMALL_FP8's model and the package's
# difference file (each changed entry XOR CC_SMALL_FP8's, so it holds none of NVIDIA's weights), installed only when
# their SHA-256 matches. When that fails the other networks are installed as usual and it is greyed out in game.
function New-DeltaWeights([string]$basePack, [string]$delta, [string]$out) {
    # An entry the pack does not have is ADDED (CC_SILVER_AARDWOLD_OPTIMIZED's levels in one pack: "performance/<name>"):
    # its bytes XOR the pack's entry named by the rest after the first "/", as the pack was; the result has the added
    # entries after the pack's own (index and data; the pack's own entries move by the added index lines).
    # (delta_weights.py apply, the same.)
    $pack = [System.IO.File]::ReadAllBytes($basePack)
    if ([System.Text.Encoding]::ASCII.GetString($pack, 0, 8) -ne 'NRMODEL1') { throw "$basePack is not a model pack" }
    $countPack = [BitConverter]::ToUInt32($pack, 8)
    $index = @{}; $at = 16
    for ($k = 0; $k -lt $countPack; $k++) {
        $n = [BitConverter]::ToUInt32($pack, $at)
        $name = [System.Text.Encoding]::UTF8.GetString($pack, $at + 4, $n)
        $index[$name] = @([BitConverter]::ToUInt64($pack, $at + 4 + $n), [BitConverter]::ToUInt64($pack, $at + 12 + $n))
        $at += 4 + $n + 16
    }
    $indexEnd = $at
    $d = [System.IO.File]::ReadAllBytes($delta)
    if ([System.Text.Encoding]::ASCII.GetString($d, 0, 8) -ne 'NRXDIFF1') { throw "$delta is not a weights difference" }
    $count = [BitConverter]::ToUInt32($d, 8)
    $orig = $null; $at = 12   # the pack as it was, kept only when the difference adds entries
    for ($k = 0; $k -lt $count; $k++) {
        $n = [BitConverter]::ToUInt32($d, $at)
        if (-not $index.ContainsKey([System.Text.Encoding]::UTF8.GetString($d, $at + 4, $n))) { $orig = [byte[]]$pack.Clone(); break }
        $at += 4 + $n + 8 + [int64][BitConverter]::ToUInt64($d, $at + 4 + $n)
    }
    $added = New-Object System.Collections.Generic.List[object]
    $at = 12
    for ($k = 0; $k -lt $count; $k++) {
        $n = [BitConverter]::ToUInt32($d, $at)
        $name = [System.Text.Encoding]::UTF8.GetString($d, $at + 4, $n)
        $size = [BitConverter]::ToUInt64($d, $at + 4 + $n)
        $at += 4 + $n + 8
        if (-not $index.ContainsKey($name)) {
            $slash = $name.IndexOf('/')
            $base = if ($slash -ge 0) { $name.Substring($slash + 1) } else { '' }
            if (-not $index.ContainsKey($base) -or $index[$base][1] -ne $size) { throw "${name}: an added entry without $base of $size bytes in $basePack" }
            $boff = [int64]$index[$base][0]
            $bytes = New-Object byte[] $size
            for ($i = 0; $i -lt $size; $i++) { $bytes[$i] = $orig[$boff + $i] -bxor $d[$at + $i] }
            $added.Add(@($name, $bytes))
        } else {
            if ($index[$name][1] -ne $size) { throw "${name}: not in $basePack with $size bytes" }
            $off = [int64]$index[$name][0]
            for ($i = 0; $i -lt $size; $i++) { $pack[$off + $i] = $pack[$off + $i] -bxor $d[$at + $i] }
        }
        $at += [int64]$size
    }
    if ($at -ne $d.Length) { throw "${delta}: $($d.Length - $at) bytes left over" }
    if ($added.Count -gt 0) {
        $grow = 0; foreach ($e in $added) { $grow += 4 + [System.Text.Encoding]::UTF8.GetByteCount($e[0]) + 16 }
        $ms = New-Object System.IO.MemoryStream; $bw = New-Object System.IO.BinaryWriter($ms)
        $bw.Write($pack, 0, 8); $bw.Write([uint32]($countPack + $added.Count)); $bw.Write($pack, 12, 4)
        $at = 16
        for ($k = 0; $k -lt $countPack; $k++) {
            $n = [BitConverter]::ToUInt32($pack, $at)
            $bw.Write($pack, $at, 4 + $n)
            $bw.Write([uint64]([BitConverter]::ToUInt64($pack, $at + 4 + $n) + $grow))
            $bw.Write([uint64]([BitConverter]::ToUInt64($pack, $at + 12 + $n)))
            $at += 4 + $n + 16
        }
        $end = [uint64]($pack.Length + $grow)
        foreach ($e in $added) {
            $nb = [System.Text.Encoding]::UTF8.GetBytes($e[0])
            $bw.Write([uint32]$nb.Length); $bw.Write($nb); $bw.Write([uint64]$end); $bw.Write([uint64]$e[1].Length); $end += [uint64]$e[1].Length
        }
        $bw.Write($pack, $indexEnd, $pack.Length - $indexEnd)
        foreach ($e in $added) { $bw.Write([byte[]]$e[1]) }
        $bw.Flush(); $pack = $ms.ToArray()
    }
    [System.IO.File]::WriteAllBytes($out, $pack)
}
$smallFp8OptFrom = $null
if ($haveSmallFp8Optimized -and $haveSmallFp8) {
    Say 'Making CC_SMALL_FP8_OPTIMIZED''s weights ...'
    $smallFp8OptSha = ((Get-Content -LiteralPath (Join-Path $smallData 'CC_SMALL_FP8_OPTIMIZED.bin.sha256') -Raw).Trim() -split '\s+')[0]
    $smallFp8OptFrom = Join-Path ([System.IO.Path]::GetTempPath()) ("dlssnr-amd-CC_SMALL_FP8_OPTIMIZED-$([guid]::NewGuid().ToString('N')).bin")
    try {
        New-DeltaWeights $smallFp8From (Join-Path $smallData 'CC_SMALL_FP8_OPTIMIZED.delta') $smallFp8OptFrom
        if ((Get-FileHash -LiteralPath $smallFp8OptFrom -Algorithm SHA256).Hash -ne $smallFp8OptSha) { throw 'the weights have the wrong checksum (model or package incomplete?)' }
    } catch {
        Remove-Item -LiteralPath $smallFp8OptFrom -Force -ErrorAction SilentlyContinue
        $smallFp8OptFrom = $null
        Fail "CC_SMALL_FP8_OPTIMIZED's weights could not be made ($($_.Exception.Message))."
    }
}
if (-not $smallFp8OptFrom -and $Model -eq 'CC_SMALL_FP8_OPTIMIZED') { Fail 'CC_SMALL_FP8_OPTIMIZED weights are missing.' }
# CC_SILVER_AARDWOLD_OPTIMIZED's weights the same way, from CC_SILVER_AARDWOLD's model and the package's difference file.
$silverOptFrom = $null
if ($haveSilverAardwoldOptimized) {
    Say 'Making CC_SILVER_AARDWOLD_OPTIMIZED''s weights ...'
    $silverOptSha = ((Get-Content -LiteralPath (Join-Path $silverData 'CC_SILVER_AARDWOLD_OPTIMIZED.bin.sha256') -Raw).Trim() -split '\s+')[0]
    $silverOptFrom = Join-Path ([System.IO.Path]::GetTempPath()) ("dlssnr-amd-CC_SILVER_AARDWOLD_OPTIMIZED-$([guid]::NewGuid().ToString('N')).bin")
    try {
        New-DeltaWeights $modelFrom (Join-Path $silverData 'CC_SILVER_AARDWOLD_OPTIMIZED.delta') $silverOptFrom
        if ((Get-FileHash -LiteralPath $silverOptFrom -Algorithm SHA256).Hash -ne $silverOptSha) { throw 'the weights have the wrong checksum (model or package incomplete?)' }
    } catch {
        Remove-Item -LiteralPath $silverOptFrom -Force -ErrorAction SilentlyContinue
        $silverOptFrom = $null
        if ($smallFp8OptFrom) { Remove-Item -LiteralPath $smallFp8OptFrom -Force -ErrorAction SilentlyContinue }
        Fail "CC_SILVER_AARDWOLD_OPTIMIZED ($Gpu) failed. $($_.Exception.Message)"
    }
}
# Only RDNA 3 and 3.5 use the original four levels and their INT4 tables.
$silverInt4From = $null
$silverInt4Data = Join-Path $here 'dlssnr-amd\CC_SILVER_AARDWOLD_OPTIMIZED-ultra'
if ($rdna3 -and $haveInt4 -and $silverOptFrom) {
    $generator = Join-Path $here 'model-tools\dlssnr-int4-weights.exe'
    $hashFile = Join-Path $here 'model-tools\CC_SILVER_AARDWOLD_OPTIMIZED_INT4.bin.sha256'
    if (-not (Test-Path -LiteralPath $generator) -or -not (Test-Path -LiteralPath $hashFile)) {
        Fail 'The int4 files of the package are incomplete; unpack the package again.'
    }
    $int4Sha = ((Get-Content -LiteralPath $hashFile -Raw).Trim() -split '\s+')[0]
    $silverInt4From = Join-Path ([System.IO.Path]::GetTempPath()) ("dlssnr-amd-CC_SILVER_AARDWOLD_OPTIMIZED_INT4-$([guid]::NewGuid().ToString('N')).bin")
    Say 'Making the weights of CC_SILVER_AARDWOLD_OPTIMIZED''s int4 layers ...'
    & $generator --network CC_SILVER_AARDWOLD_OPTIMIZED $silverOptFrom $silverInt4Data $silverInt4From
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $silverInt4From) -or
        (Get-FileHash -LiteralPath $silverInt4From -Algorithm SHA256).Hash -ne $int4Sha) {
        Remove-Item -LiteralPath $silverInt4From -Force -ErrorAction SilentlyContinue
        $silverInt4From = $null
        Remove-Item -LiteralPath $silverOptFrom -Force -ErrorAction SilentlyContinue
        if ($smallFp8OptFrom) { Remove-Item -LiteralPath $smallFp8OptFrom -Force -ErrorAction SilentlyContinue }
        Fail 'CC_SILVER_AARDWOLD_OPTIMIZED INT4 weights failed verification.'
    }
}
# CC_SMALL_FP8_OPTIMIZED's int4 layers (Ultra Performance, RDNA 3 / 3.5): made from its weights (just made) and the package's
# tables (dlssnr-amd\CC_SMALL_FP8_OPTIMIZED-ultra), checked against the tested result; and the 1440p-class frames' own
# (CC_SMALL_FP8_OPTIMIZED-ultra\vit-sink).
# If that fails, its Ultra Performance is greyed out in game (with the reason) and Performance runs; without the second
# file, Ultra Performance runs as Performance at 1440p-class resolutions.
$smallFp8Int4From = $null
$smallFp8Int4SinkFrom = $null
$smallFp8Int4Data = Join-Path $here 'dlssnr-amd\CC_SMALL_FP8_OPTIMIZED-ultra'
if ($rdna3 -and $haveInt4 -and $smallFp8OptFrom -and (Test-Path -LiteralPath $smallFp8Int4Data -PathType Container)) {
    $generator = Join-Path $here 'model-tools\dlssnr-int4-weights.exe'
    $hashFile = Join-Path $here 'model-tools\CC_SMALL_FP8_OPTIMIZED_INT4.bin.sha256'
    $sinkHashFile = Join-Path $here 'model-tools\CC_SMALL_FP8_OPTIMIZED_INT4_SINK.bin.sha256'
    if (-not (Test-Path -LiteralPath $generator) -or -not (Test-Path -LiteralPath $hashFile) -or -not (Test-Path -LiteralPath $sinkHashFile)) {
        Fail 'The int4 files of the package are incomplete; unpack the package again.'
    }
    Say 'Making the weights of CC_SMALL_FP8_OPTIMIZED''s int4 layers ...'
    $smallFp8Int4Sha = ((Get-Content -LiteralPath $hashFile -Raw).Trim() -split '\s+')[0]
    $smallFp8Int4From = Join-Path ([System.IO.Path]::GetTempPath()) ("dlssnr-amd-CC_SMALL_FP8_OPTIMIZED_INT4-$([guid]::NewGuid().ToString('N')).bin")
    & $generator --network CC_SMALL_FP8_OPTIMIZED $smallFp8OptFrom $smallFp8Int4Data $smallFp8Int4From
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $smallFp8Int4From) -or
        (Get-FileHash -LiteralPath $smallFp8Int4From -Algorithm SHA256).Hash -ne $smallFp8Int4Sha) {
        Remove-Item -LiteralPath $smallFp8Int4From -Force -ErrorAction SilentlyContinue
        $smallFp8Int4From = $null
        Fail 'Could not generate or verify CC_SMALL_FP8_OPTIMIZED_INT4.bin.'
    } else {
        $sinkSha = ((Get-Content -LiteralPath $sinkHashFile -Raw).Trim() -split '\s+')[0]
        $smallFp8Int4SinkFrom = Join-Path ([System.IO.Path]::GetTempPath()) ("dlssnr-amd-CC_SMALL_FP8_OPTIMIZED_INT4_SINK-$([guid]::NewGuid().ToString('N')).bin")
        & $generator --network CC_SMALL_FP8_OPTIMIZED --sink $smallFp8OptFrom $smallFp8Int4Data $smallFp8Int4SinkFrom
        if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $smallFp8Int4SinkFrom) -or
            (Get-FileHash -LiteralPath $smallFp8Int4SinkFrom -Algorithm SHA256).Hash -ne $sinkSha) {
            Remove-Item -LiteralPath $smallFp8Int4SinkFrom -Force -ErrorAction SilentlyContinue
            $smallFp8Int4SinkFrom = $null
            Fail 'Could not generate or verify CC_SMALL_FP8_OPTIMIZED_INT4_SINK.bin.'
        }
    }
}

# LumeniteFX is fetched and its interface checked before anything is installed: if anything is wrong, nothing is.
$lumeniteFx = $null
if ($Lumenite -eq 'on') {
    $feedFx = Join-Path $here 'reshade\reshade-shaders\Shaders\DLSS5_Feed.fx'
    if ($LumeniteZip) {
        $LumeniteZip = $LumeniteZip.Trim('"')
        if (-not (Test-Path -LiteralPath $LumeniteZip -PathType Leaf)) { Fail "Not found: $LumeniteZip" }
        $lumeniteSrc = (Resolve-Path -LiteralPath $LumeniteZip).Path
    } else {
        $lumeniteSrc = Join-Path $here "lumenite\LumeniteFX-$LumeniteCommit.zip"
        if (-not (Test-Path -LiteralPath $lumeniteSrc -PathType Leaf)) {
            $url = "https://github.com/umar-afzaal/LumeniteFX/archive/$LumeniteCommit.zip"
            Say "Downloading LumeniteFX from its author's GitHub ($url) ..."
            $part = "$lumeniteSrc.part"
            try {
                New-Item -ItemType Directory -Force -Path (Split-Path -Parent $lumeniteSrc) | Out-Null
                [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
                Invoke-WebRequest -UseBasicParsing -Uri $url -OutFile $part
                Move-Item -LiteralPath $part -Destination $lumeniteSrc -Force
            } catch {
                Remove-Item -LiteralPath $part -Force -ErrorAction SilentlyContinue
                Say 'The download failed; nothing was installed. On https://github.com/umar-afzaal/LumeniteFX, Code > Download ZIP'
                Fail 'downloads it; then install with -LumeniteZip <the downloaded zip>.'
            }
        }
    }
    try { $lumeniteFx = Read-Lumenite $lumeniteSrc $feedFx }
    catch { Say $_.Exception.Message; Fail 'This LumeniteFX cannot be used (the reason is above); nothing was installed.' }
    $got = Get-ZipComment $lumeniteSrc
    if ($got -and $got -ne $LumeniteCommit) {
        Say "Note: this LumeniteFX is commit $($got.Substring(0, [Math]::Min(7, $got.Length))), not $($LumeniteCommit.Substring(0, 7)) this package was tested with. Its interface checks passed; installing it."
    }
}
if (Test-Path -LiteralPath $manifest) { Say 'Found a previous installation, removing it first.'; Remove-Installed }
# Files an earlier uninstall could not put back are still in dlssnr-amd-backup\: an install now would move the game's
# files of those names there too, over them - stopped until they are dealt with.
if ((Test-Path -LiteralPath $backup) -and @(Get-ChildItem -LiteralPath $backup -Force).Count -gt 0) {
    Fail "$backup holds files an earlier uninstall did not put back. Put them where they belong (or delete them), then install again."
}

Set-Content -LiteralPath $manifest -Value "F $ManifestName" -Encoding UTF8
# Install the optimized networks for the selected GPU family, including on reinstall.
$root = Join-Path $game 'dlssnr-amd'
Save-Existing 'dlssnr-amd'
New-Item -ItemType Directory -Path $root -Force | Out-Null
Record 'D dlssnr-amd'
foreach ($item in Get-ChildItem -LiteralPath (Join-Path $here 'dlssnr-amd') -Force) {
    if ($rdna3 -and $item.Name -in 'CC_SMALL_FP8_OPTIMIZED','CC_SILVER_AARDWOLD_OPTIMIZED') { continue }
    if (-not $rdna3 -and $item.Name -match '^CC_(SMALL_FP8|SILVER_AARDWOLD)_OPTIMIZED-') { continue }
    if ($item.Name -match '^CC_(SMALL_FP8|SILVER_AARDWOLD)_OPTIMIZED.*\.bin$') { continue }
    Copy-Item -LiteralPath $item.FullName -Destination $root -Recurse -Force
}
# Only the newly copied package tree is touched. Save-Existing moved the game's
# previous directory aside before the copy.
if (-not $rdna3) {
    $old = Join-Path $root 'aco\rdna3'
    foreach ($name in 'CC_SMALL_FP8_OPTIMIZED','CC_SMALL_FP8_OPTIMIZED-performance','CC_SMALL_FP8_OPTIMIZED-ultra',
                      'CC_SILVER_AARDWOLD_OPTIMIZED','CC_SILVER_AARDWOLD_OPTIMIZED-balanced',
                      'CC_SILVER_AARDWOLD_OPTIMIZED-performance','CC_SILVER_AARDWOLD_OPTIMIZED-ultra') {
        $path = Join-Path $old $name
        if (Test-Path -LiteralPath $path -PathType Container) { Remove-Item -LiteralPath $path -Recurse -Force }
    }
}
Get-ChildItem -LiteralPath $root -Recurse -File | Unblock-File -ErrorAction SilentlyContinue
if ($modelFrom -ne $modelPath) { Copy-Item -LiteralPath $modelFrom -Destination (Join-Path $game 'dlssnr-amd\CC_SILVER_AARDWOLD.bin') -Force }
if ($haveSmallFp8 -and $smallFp8From -ne $smallFp8Path) { Copy-Item -LiteralPath $smallFp8From -Destination (Join-Path $game 'dlssnr-amd\CC_SMALL_FP8.bin') -Force }
if ($silverInt4From) {
    try { Put-File $silverInt4From 'dlssnr-amd\CC_SILVER_AARDWOLD_OPTIMIZED_INT4.bin' }
    finally { Remove-Item -LiteralPath $silverInt4From -Force -ErrorAction SilentlyContinue }
}
if ($smallFp8OptFrom) {
    try { Put-File $smallFp8OptFrom $smallPack }
    finally { Remove-Item -LiteralPath $smallFp8OptFrom -Force -ErrorAction SilentlyContinue }
}
if ($smallFp8Int4From) {
    try { Put-File $smallFp8Int4From 'dlssnr-amd\CC_SMALL_FP8_OPTIMIZED_INT4.bin' }
    finally { Remove-Item -LiteralPath $smallFp8Int4From -Force -ErrorAction SilentlyContinue }
}
if ($smallFp8Int4SinkFrom) {
    try { Put-File $smallFp8Int4SinkFrom 'dlssnr-amd\CC_SMALL_FP8_OPTIMIZED_INT4_SINK.bin' }
    finally { Remove-Item -LiteralPath $smallFp8Int4SinkFrom -Force -ErrorAction SilentlyContinue }
}
if ($silverOptFrom) {
    try { Put-File $silverOptFrom $silverPack }
    finally { Remove-Item -LiteralPath $silverOptFrom -Force -ErrorAction SilentlyContinue }
}
$exeName = [System.IO.Path]::GetFileNameWithoutExtension($exe)
Record-Logs @('dlssnr-amd.log', 'dlssnr-amd-crash.dmp')

# Other ReShade add-ons in the game folder (installed earlier) would load too; move them to the backup folder.
function Move-OtherAddons {
    foreach ($item in Get-ChildItem -LiteralPath $game -File | Where-Object { $_.Extension -in '.addon', ".addon$bits" }) {
        if ($item.Name -ne $addon) { Save-Existing $item.Name; Say "Moved another ReShade add-on aside: $($item.Name)" }
    }
}
# ReShade's files. $asLayer: as a Vulkan layer (DX9 through DXVK, Vulkan games), found by the Vulkan loader in the
# game folder; otherwise ReShade itself goes in as dxgi.dll (DX10/11/12 games).
function Put-ReShade([bool]$asLayer) {
    Move-OtherAddons
    foreach ($item in Get-ChildItem -LiteralPath (Join-Path $here 'reshade')) {
        if ($item.Name -eq 'ReShadePreset-d3d9.ini') { continue }
        if ($item.Name -eq 'vk-override') { continue }
        if ($item.Extension -in '.addon32', '.addon64' -and $item.Name -ne $addon) { continue }
        if ($item.Name -in 'ReShade32.dll', 'ReShade64.dll' -and (-not $asLayer -or $item.Name -ne $reshadeDll)) { continue }
        if ($item.PSIsContainer) { Put-Tree $item.FullName $item.Name } else { Put-File $item.FullName $item.Name }
    }
    if ($asLayer) {
        Save-Existing 'vk-override'
        New-Item -ItemType Directory -Force -Path (Join-Path $game 'vk-override\implicit_layer') | Out-Null
        Record 'D vk-override'
        Put-File (Join-Path $here "reshade\vk-override\implicit_layer\ReShade$bits.json") "vk-override\implicit_layer\ReShade$bits.json"
    } else { Put-File (Join-Path $here "reshade\$reshadeDll") 'dxgi.dll' }
    Record-Logs @('ReShade.log')
}

if ($Route -eq 'optiscaler') {
    # OptiScaler as released (its files unmodified): the selected DLL name, its ini, its OptiScaler\ folder; its
    # licences go into that folder (a Licenses folder of the game's own is not touched). Our NR plugin into
    # OptiScaler\plugins; NR Control's probe into dlssnr-amd\. The game keeps the system's own D3D11 / D3D12: NR runs
    # on a Vulkan device of its own and shares the frame with it. OptiScaler\ file by file: other plugins in
    # OptiScaler\plugins (OpenRR's openrr-amd.asi) stay where they are, before and after our install and on uninstall.
    $rel = Join-Path $here 'optiscaler\release'
    Put-File (Join-Path $rel 'OptiScaler.dll') $OptiScalerDll
    Put-File (Join-Path $rel 'OptiScaler.ini') 'OptiScaler.ini'
    Put-Files (Join-Path $rel 'OptiScaler') 'OptiScaler'
    Put-Dir 'OptiScaler\Licenses'
    if (Test-Path -LiteralPath (Join-Path $rel 'Licenses')) { Put-Files (Join-Path $rel 'Licenses') 'OptiScaler\Licenses' }
    Put-File (Join-Path $here 'optiscaler\OptiScaler_LICENSE.txt') 'OptiScaler\Licenses\OptiScaler_LICENSE.txt'
    Put-File (Join-Path $here 'optiscaler\OptiScaler_SOURCE.txt') 'OptiScaler\Licenses\OptiScaler_SOURCE.txt'
    Put-Dir 'OptiScaler\plugins'
    Put-File (Join-Path $here 'optiscaler\asi\dlssnr-amd.asi') 'OptiScaler\plugins\dlssnr-amd.asi'
    Copy-Item -LiteralPath (Join-Path $here 'optiscaler\asi\nr_present_probe.exe') -Destination (Join-Path $game 'dlssnr-amd') -Force
    Record-Logs @('OptiScaler.log')

    # OptiScaler loads the .asi plugins in OptiScaler\plugins only when asked to; its own log (OptiScaler.log, which the
    # Logs choice collects) is written only when asked for too. Its frame generation on / off key is End by default,
    # NR Control's key too (one press would open the menu and switch frame generation): no key, frame generation is
    # switched in OptiScaler's menu (Insert). Every key here ships in the release's OptiScaler.ini and is rewritten in
    # place: a key renamed upstream shows up rather than being silently ignored.
    $ini = Join-Path $game 'OptiScaler.ini'
    $wanted = [ordered]@{
        'Plugins|LoadAsiPlugins' = 'true'
        'Log|LogToFile'          = 'true'
        'Log|LogLevel'           = '1'
        'Menu|FGShortcutKey'     = '-1'
    }
    $raw = [System.IO.File]::ReadAllText($ini)
    $newline = if ($raw.Contains("`r`n")) { "`r`n" } else { "`n" }
    $lines = $raw -split [regex]::Escape($newline)
    $section = $null; $seen = @{}
    for ($i = 0; $i -lt $lines.Length; $i++) {
        if ($lines[$i] -match '^\s*\[([^\]]+)\]') { $section = $Matches[1]; continue }
        if ($section -and $lines[$i] -match '^\s*([A-Za-z0-9_]+)\s*=') {
            $key = "$section|$($Matches[1])"
            if ($wanted.Contains($key) -and -not $seen.ContainsKey($key)) { $lines[$i] = "$($Matches[1])=$($wanted[$key])"; $seen[$key] = 1 }
        }
    }
    [System.IO.File]::WriteAllText($ini, ($lines -join $newline))
    foreach ($key in $wanted.Keys) { if (-not $seen.ContainsKey($key)) { Fail "OptiScaler.ini has no $key; this OptiScaler is not the one this package was made with." } }
} elseif ($Route -eq 'reshade-feeder') {
    # DX10/11/12 games keep the system's own D3D; ReShade goes in as dxgi.dll.
    Put-ReShade $false
} else {
    # DX9: DXVK moves the game to Vulkan, ReShade runs as a Vulkan layer. Vulkan games: only the ReShade layer.
    # The Vulkan loader in the game folder never calls DXGI and finds ReShade's layer beside it.
    Put-File (Join-Path $here "vulkan\vulkan-1.dll") 'vulkan-1.dll'
    if ($Route -eq 'reshade-feeder-dx9') {
        Put-File (Join-Path $here "dxvk\d3d9.dll") 'd3d9.dll'
        Put-File (Join-Path $here "dxvk\dxgi.dll") 'dxgi.dll'
        Record-Logs @("${exeName}_dxgi.log", "${exeName}_d3d9.log")
    }
    Put-ReShade $true
    if ($Route -eq 'reshade-feeder-dx9') {
        Copy-Item -LiteralPath (Join-Path $here 'reshade\ReShadePreset-d3d9.ini') -Destination (Join-Path $game 'ReShadePreset.ini') -Force
    }
}
if ($lumeniteFx) {
    # into reshade-shaders\ (the whole folder is recorded and removed with the rest); ReShadePreset.ini switched to
    # LumeniteFX: DLSS5_MV_PROVIDER=3, Lumenite_Kernel on (VORT off), sorted before DLSS5_Feed
    $n = Install-Lumenite $lumeniteFx (Join-Path $game 'reshade-shaders')
    Say "LumeniteFX: $n files installed into $(Join-Path $game 'reshade-shaders')"
    $preset = Join-Path $game 'ReShadePreset.ini'
    $lines = [System.IO.File]::ReadAllLines($preset)
    for ($i = 0; $i -lt $lines.Count; $i++) {
        if ($lines[$i] -like 'PreprocessorDefinitions=*') { $lines[$i] = $lines[$i].Replace('DLSS5_MV_PROVIDER=2', 'DLSS5_MV_PROVIDER=3') }
        elseif ($lines[$i] -like 'Techniques=*') { $lines[$i] = $lines[$i].Replace('vort_MotionEffects@vort_Motion.fx', 'Lumenite_Kernel@lumenite_Kernel.fx') }
        elseif ($lines[$i] -like 'TechniqueSorting=*') { $lines[$i] = 'TechniqueSorting=Lumenite_Kernel@lumenite_Kernel.fx,' + $lines[$i].Substring(17) }
    }
    [System.IO.File]::WriteAllText($preset, (($lines -join "`r`n") + "`r`n"))
    $text = [System.IO.File]::ReadAllText($preset)
    if ($text -cnotmatch '(?m)^PreprocessorDefinitions=.*DLSS5_MV_PROVIDER=3' -or $text -cnotmatch '(?m)^Techniques=Lumenite_Kernel@lumenite_Kernel\.fx,DLSS5_Feed@DLSS5_Feed\.fx') {
        Fail "ReShadePreset.ini could not be switched to LumeniteFX ($preset)."
    }
}

# dlssnr-amd.ini is written at install with every setting and its description (a reinstall writes the defaults
# again). Uninstall deletes it.
if ($Route -eq 'optiscaler' -and $RenoDX -eq 'on') { $iniSrc = 'ini\dlssnr-amd-optiscaler-renodx.ini' }
elseif ($Route -eq 'optiscaler') { $iniSrc = 'ini\dlssnr-amd-optiscaler.ini' }
else { $iniSrc = 'ini\dlssnr-amd-addon.ini' }
$iniDst = Join-Path $game 'dlssnr-amd.ini'
# The RenoDX style ([RenoDX] Enabled = 1 on the ReShade routes; the OptiScaler route has a file of its own), the
# network a game starts with ([Network] Model).
$lines = [System.IO.File]::ReadAllLines((Join-Path $here $iniSrc), [System.Text.Encoding]::UTF8)
if (-not $rdna3) {
    $skip = $false
    $lines = @(foreach ($line in $lines) {
        if ($line -match '^\[([^\]]+)\]') { $skip = $Matches[1] -in 'CC_SMALL_FP8_OPTIMIZED','CC_SILVER_AARDWOLD_OPTIMIZED' }
        if (-not $skip) { $line }
    })
}
$section = ''; $done = @{}
for ($i = 0; $i -lt $lines.Count; $i++) {
    if ($lines[$i] -match '^\[([^\]]+)\]') { $section = $Matches[1]; continue }
    if ($section -eq 'RenoDX' -and $Route -ne 'optiscaler' -and $RenoDX -eq 'on' -and $lines[$i] -eq 'Enabled = 0') {
        $lines[$i] = 'Enabled = 1'; $done['renodx'] = 1
    } elseif ($section -eq 'Network' -and $lines[$i] -match '^Model = ') { $lines[$i] = "Model = $Model"; $done['model'] = 1 }
    elseif ($lumeniteFx -and $lines[$i] -ceq 'MotionVectors=vort') { $lines[$i] = 'MotionVectors=lumenite'; $done['lumenite'] = 1 }
}
if ($lumeniteFx -and -not $done['lumenite']) { Fail 'dlssnr-amd.ini: could not set MotionVectors=lumenite.' }
if (-not $done['model'] -or ($Route -ne 'optiscaler' -and $RenoDX -eq 'on' -and -not $done['renodx'])) {
    Fail 'The package''s dlssnr-amd.ini is not as expected; unpack the package again.'
}
Save-Existing 'dlssnr-amd.ini'   # (one put there by hand: moved aside, back on uninstall)
[System.IO.File]::WriteAllText($iniDst, (($lines -join "`r`n") + "`r`n"), (New-Object System.Text.UTF8Encoding($false)))
# The same file kept in dlssnr-amd\: a dlssnr-amd.ini that is deleted comes back from it at the next start, with the
# choices made here (NR writes its built-in defaults only when this copy is missing too).
[System.IO.File]::WriteAllText((Join-Path $game 'dlssnr-amd\dlssnr-amd.default.ini'), (($lines -join "`r`n") + "`r`n"),
    (New-Object System.Text.UTF8Encoding($false)))
# The game's folder cannot be written while the game runs (Game Pass, Program Files): NR reads the copy in its folder in
# Documents - written again too, so the choices made here count there as well.
Record-Logs @('dlssnr-amd.ini') -Ours
# (run elevated by this script: the player's own run does it after this one)
if (-not $Elevated) { Set-NrDocumentsIni $iniDst }

Say ''
$style = if ($RenoDX -eq 'on') { 'RenoDX style' } else { 'wilsjo2 style' }
Say "Installed the $Route route into: $game ($style)"
Say "Networks installed: $(if ($haveSmallFp8) { 'CC_SMALL_FP8, ' })$(if ($smallFp8OptFrom) { 'CC_SMALL_FP8_OPTIMIZED' + $(if ($rdna3 -and -not $smallFp8Int4From) { ' (without its int4 layers)' }) + ', ' })CC_SILVER_AARDWOLD$(if ($silverOptFrom) { ', CC_SILVER_AARDWOLD_OPTIMIZED' + $(if ($rdna3 -and -not $silverInt4From) { ' (without its int4 layers)' }) }); games start with $Model."
Say "Switch the network in game at any time: the drop-down in $(if ($Route -eq 'optiscaler') { 'NR Control (End)' } else { 'ReShade''s Add-ons page' }), or Ctrl+F11 to cycle; settings: [Network] in dlssnr-amd.ini."
Say 'The network runs as machine code made in advance by the ACO compiler (ACO Mode). When your driver cannot take it,'
Say "$(if ($Route -eq 'optiscaler') { 'NR Control' } else { 'ReShade''s Add-ons page' }) and dlssnr-amd.log say why; RDNA4 then runs the network compiled by the AMD driver"
Say '(without CC_SMALL_FP8_OPTIMIZED and CC_SILVER_AARDWOLD_OPTIMIZED); RDNA3 and RDNA3.5 have no NR then.'
if ($Route -eq 'optiscaler') {
    Say 'In game, turn on DLSS, FSR or XeSS in the game''s settings. End opens NR Control (DirectX 11 / 12 and Vulkan games: every'
    Say 'NR setting: processing, network, Passes); Insert opens the OptiScaler menu (upscaling and frame generation only).'
    Say 'If NR Control keeps waiting for the game''s upscaler, set [Spoofing] Dxgi=false in OptiScaler.ini and try again.'
    Say 'If colours turn green or grainy after NR (007 First Light, for example), try [Preprocess] in dlssnr-amd.ini, or press Ctrl+F10 in the game.'
    Say 'F5 takes screenshots (the same frame without and with NR) into NR Screenshots in the game folder (in Documents\DLSSNR-AMD when the game folder cannot be written while it runs).'
} else {
    Say 'In the game, Home opens ReShade; the settings are on the Add-ons page, or edit dlssnr-amd.ini directly.'
    if ($lumeniteFx) {
        Say 'Motion vectors: LumeniteFX Kernel (by Afzaal (Kaidō), https://github.com/umar-afzaal/LumeniteFX, AGNYA licence;'
        Say '  not part of this project, installed unchanged from its author''s GitHub). Motion vectors on the Add-ons page switches back to VORT;'
        Say '  when LumeniteFX cannot be used in game, VORT runs that time and dlssnr-amd.log says why.'
    }
    if ($RenoDX -eq 'on') {
        Say 'Processing before and after NR: the RenoDX style ([RenoDX] Enabled = 1 in dlssnr-amd.ini), settings on the Add-ons page (that is [RenoDX]).'
    } else {
        Say 'Processing before and after NR: the wilsjo2 style ([RenoDX] Enabled = 0), settings on the Add-ons page (that is [DlssNr]).'
    }
    Say 'For stacking use Passes on the Add-ons page. F5 takes screenshots (the same frame without and with NR) into NR Screenshots in the game folder (in Documents\DLSSNR-AMD when the game folder cannot be written while it runs).'
}
Say 'The first time NR runs in a game the network has to compile; it takes effect after about a minute. This happens once for each game.'
Say 'Uninstall: run install.bat again and choose 5.'
Finish 0
