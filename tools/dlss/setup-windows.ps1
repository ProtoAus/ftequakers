#requires -Version 7.4
# Local, opt-in setup. Run the copy in the engine source tree, not a game download.
[CmdletBinding(SupportsShouldProcess)]
param(
    [switch] $Guided,
    [string] $GameDir,
    [ValidateSet('SR','NR','Both')][string] $Effect = 'Both',
    [string] $NrArchive,
    [switch] $BuildCompanion
)
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true

function Assert-Hash($Path, $Expected) {
    if ((Get-FileHash -Algorithm SHA256 -LiteralPath $Path).Hash -ne $Expected) {
        throw "SHA256 mismatch for $([IO.Path]::GetFileName($Path)). Check your file version; setup will not overwrite a different version."
    }
}

function Assert-Nvidia($Path) {
    $s = Get-AuthenticodeSignature -LiteralPath $Path
    if ($s.Status -ne 'Valid' -or $s.SignerCertificate.GetNameInfo('SimpleName', $false) -ne 'NVIDIA Corporation') {
        throw "NVIDIA signature check failed: $Path"
    }
}

function Assert-PlainPath($Path) {
    # Reject junctions and links, including dangling links and linked parents.
    for ($part = [IO.Path]::GetFullPath($Path); $part; $part = [IO.Path]::GetDirectoryName($part)) {
        $item = [IO.FileInfo]::new($part)
        if ($item.LinkTarget -or ($item.Attributes -ne -1 -and ($item.Attributes -band [IO.FileAttributes]::ReparsePoint))) {
            throw "Choose a local folder without links or junctions: $part"
        }
    }
}

function Publish-DlssFiles($Stage, $Dest, $Names) {
    Assert-PlainPath $Dest
    if (![IO.Directory]::Exists($Dest)) {
        # A first installation becomes visible as a complete directory in one rename.
        [IO.Directory]::Move($Stage, $Dest)
        return
    }
    # Existing installations: never replace, follow links or remove unrelated files.
    $added = @()
    try {
        foreach ($name in $Names) {
            $file = Join-Path $Dest $name
            $src = Join-Path $Stage $name
            Assert-PlainPath $file
            if ([IO.File]::Exists($file)) {
                Assert-Hash $file (Get-FileHash -LiteralPath $src).Hash
                continue
            }
            $hash = (Get-FileHash -LiteralPath $src).Hash
            [IO.File]::Move($src, $file)
            $added += @{ Path = $file; Hash = $hash }
        }
    } catch {
        foreach ($entry in $added) {
            try {
                Assert-PlainPath $entry.Path
                Assert-Hash $entry.Path $entry.Hash
                [IO.File]::Delete($entry.Path)
            } catch { Write-Warning "Check $($entry.Path) manually. $_" }
        }
        throw
    }
}

function Get-SetupFile($Url, $Path, $Hash, $Source) {
    if ($Source) { [IO.File]::Copy($Source, $Path) }
    else { Invoke-WebRequest -Uri $Url -OutFile $Path -MaximumRedirection 0 -MaximumRetryCount 1 }
    Assert-Hash $Path $Hash
}

function Import-Compiler {
    # Set up only this pwsh process, without evaluating text from the folder picker.
    $locator = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
    if (Test-Path -LiteralPath $locator -PathType Leaf) {
        $vs = & $locator -latest -products '*' -version '[17.0,18.0)' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
        if ($vs) {
            Import-Module (Join-Path $vs 'Common7/Tools/Microsoft.VisualStudio.DevShell.dll')
            Enter-VsDevShell -VsInstallPath $vs -DevCmdArguments '-arch=x64 -host_arch=x64' -SkipAutomaticLocation
        }
    }
    if ($env:VisualStudioVersion -ne '17.0' -or $env:VSCMD_ARG_TGT_ARCH -ne 'x64') {
        throw 'First build requires Visual Studio 2022 or Build Tools with Desktop development with C++ and a Windows SDK. Alternatively supply a trusted companion.'
    }
}

function Install-Dlss {
    if (!$IsWindows -or $env:GITHUB_ACTIONS -or [Runtime.InteropServices.RuntimeInformation]::OSArchitecture -ne 'X64') {
        throw 'Setup is only for a local Windows x64 game. For Linux SR see README.md.'
    }
    if ($Guided -and !$GameDir) {
        Add-Type -AssemblyName System.Windows.Forms
        $picker = [Windows.Forms.FolderBrowserDialog]::new()
        try {
            $picker.Description = 'Choose the World of Surf folder containing ftesurf64.exe'
            $picker.ShowNewFolderButton = $false
            if ($picker.ShowDialog() -ne 'OK') { return }
            $GameDir = $picker.SelectedPath
        } finally { $picker.Dispose() }
    }
    if (!$GameDir) { throw 'Supply -GameDir or run setup-windows.cmd.' }
    $game = (Get-Item -LiteralPath $GameDir).FullName
    if (![IO.Directory]::Exists($game)) { throw 'Select the game folder, not the executable.' }
    $exe = Join-Path $game 'ftesurf64.exe'
    if ($game.StartsWith('\\') -or ![IO.File]::Exists($exe)) { throw 'Choose the local folder containing ftesurf64.exe.' }
    $dest = Join-Path $game 'dlss'
    $bridge = Join-Path $dest 'fte-ngx-sr.dll'
    Assert-PlainPath $exe
    Assert-PlainPath $bridge
    if (Get-Process -Name ftesurf64 -ErrorAction SilentlyContinue) { throw 'Close World of Surf before installing.' }
    if ($Guided) {
        $BuildCompanion = ![IO.File]::Exists($bridge)
        Write-Host '1. Both   2. Neural Rendering only   3. Super Resolution only'
        switch (Read-Host 'Pick effects (Enter to quit)') {
            '1' { $Effect = 'Both' }
            '2' { $Effect = 'NR' }
            '3' { $Effect = 'SR' }
            default { return }
        }
    }
    if ($BuildCompanion) {
        if (Test-Path -LiteralPath $bridge) { throw 'Back up your existing companion outside dlss first. It will not be overwritten.' }
        if ($env:VisualStudioVersion -ne '17.0' -or $env:VSCMD_ARG_TGT_ARCH -ne 'x64') { Import-Compiler }
    } elseif (![IO.File]::Exists($bridge)) {
        throw 'Missing fte-ngx-sr.dll. Use setup-windows.cmd for a first build, or supply a trusted companion.'
    }

    $wantNr = $Effect -ne 'SR'
    $wantSr = $Effect -ne 'NR'
    $needArchive = $wantNr -or $BuildCompanion
    if ($NrArchive -and !$needArchive) { throw '-NrArchive is not used for a runtime-only SR installation.' }
    if ($NrArchive) { $NrArchive = (Get-Item -LiteralPath $NrArchive).FullName }
    $archiveHash = '4bb8651b3ac2180f23df1f39422c489810a13d445a94dc836c876c18c93ecefe'
    $srHash = 'd00b5b0ab29c3ca101b70c3a5ecb3a01b7ef33766a3383a28a18623083e6123e'
    $nrHash = '2bc19bc09a7b89dd44f73e2ac0108fcc586e2154bdd0830f242f4f040e28789f'
    $srRoot = 'https://raw.githubusercontent.com/NVIDIA/DLSS/v310.9.16'
    $nrUrl = 'https://d1oqksizpb0e3d.cloudfront.net/rtx-remix-ngx_sdk_dlnr@2.7z'
    $nrName = 'nvngx_dlssnr.dll'
    $srName = 'nvngx_dlss.dll'
    $downloadSr = $wantSr
    $downloadNr = $wantNr
    foreach ($name in @($srName,$nrName)) {
        if (($name -eq $srName -and !$wantSr) -or ($name -eq $nrName -and !$wantNr)) { continue }
        $file = Join-Path $dest $name
        Assert-PlainPath $file
        if ([IO.File]::Exists($file)) {
            if ($name -eq $srName) { Assert-Hash $file $srHash; $downloadSr = $false }
            else { Assert-Hash $file $nrHash; $downloadNr = $false }
            Assert-Nvidia $file
            Write-Host "Already verified: $name"
        }
    }
    if (!$downloadNr -and !$downloadSr -and !$BuildCompanion) {
        Write-Host 'Nothing to install. Start Vulkan and check Settings > Graphics.'
        return
    }
    if ($downloadNr -or $BuildCompanion) {
        $sevenZip = Join-Path $env:ProgramFiles '7-Zip/7z.exe'
        if (![IO.File]::Exists($sevenZip)) { throw 'Install 7-Zip from https://www.7-zip.org/ in Program Files first.' }
        if ($NrArchive) { Write-Host "Using your existing archive: $NrArchive" }
        else { Write-Host 'NVIDIA RTX Remix: NR archive, 351 MiB (includes required build headers).' }
    }
    if ($downloadSr) { Write-Host 'NVIDIA GitHub: DLSS Super Resolution, 56 MiB.' }
    if ($BuildCompanion) { Write-Host 'Also fetch pinned build dependencies from NVIDIA and Khronos, compile and test locally.' }
    Write-Host "Destination: $dest. No existing file will be replaced."
    Write-Host 'Review https://github.com/NVIDIA/DLSS/blob/v310.9.16/LICENSE.txt and the NR archive licence before using the SDKs.'
    if (!$PSCmdlet.ShouldProcess($dest, "Prepare $Effect DLSS files")) { return }
    if ((Read-Host 'Proceed with these downloads and local setup? [y/N]') -notmatch '^(y|yes)$') { return }

    $work = [IO.Directory]::CreateTempSubdirectory('wos-dlss-').FullName
    $stage = Join-Path $game ('.dlss-' + [guid]::NewGuid().ToString('N'))
    $created = $false
    try {
        [void](New-Item -ItemType Directory -Path $stage -ErrorAction Stop)
        $created = $true
        $names = @()
        if ($downloadNr -or $BuildCompanion) {
            $archive = Join-Path $work 'nr.7z'
            Get-SetupFile $nrUrl $archive $archiveHash $NrArchive
            $members = @('LICENSE.txt')
            if ($downloadNr) { $members += "lib/Windows_x86_64/rel/$nrName" }
            & $sevenZip e $archive "-o$work" -bso0 @members
            if ($LASTEXITCODE -ne 0) { throw '7-Zip could not read the expected NVIDIA files.' }
            Assert-Hash "$work/LICENSE.txt" '3027f23ca5a46dd9cb8183fbd522983a86f64d7daac5982912bf9f214671f294'
            [IO.File]::Copy("$work/LICENSE.txt", "$stage/LICENSE-NR.txt")
            $names += 'LICENSE-NR.txt'
            if ($downloadNr) {
                [IO.File]::Copy("$work/$nrName", "$stage/$nrName")
                Assert-Hash "$stage/$nrName" $nrHash
                Assert-Nvidia "$stage/$nrName"
                $names += $nrName
            }
        }
        if ($downloadSr -or $BuildCompanion) {
            Get-SetupFile "$srRoot/LICENSE.txt" "$stage/LICENSE-DLSS.txt" 'd4216e39ebef5f9b50a6712ebb37beeb5379862a67733a9999c651f21592aaf0'
            $names += 'LICENSE-DLSS.txt'
            if ($downloadSr) {
                Get-SetupFile "$srRoot/lib/Windows_x86_64/rel/$srName" "$stage/$srName" $srHash
                Assert-Nvidia "$stage/$srName"
                $names += $srName
            }
        }
        if ($BuildCompanion) {
            & "$PSScriptRoot/ci-windows.ps1" -NrArchive $archive -OutputDll (Join-Path $stage 'fte-ngx-sr.dll')
            if (![IO.File]::Exists("$stage/fte-ngx-sr.dll")) { throw 'Companion build did not produce a DLL.' }
            $names += 'fte-ngx-sr.dll'
        }
        if (Get-Process -Name ftesurf64 -ErrorAction SilentlyContinue) { throw 'Game started during setup. Close it and retry.' }
        Publish-DlssFiles $stage $dest $names
        Write-Host 'Ready. Restart World of Surf on Vulkan. In Settings > Graphics set NVIDIA DLSS to On and pick a Render scale (0.2.11 and older: Anti-aliasing Off, then a DLSS mode).'
    } finally {
        if ($created -and [IO.Directory]::Exists($stage)) { Remove-Item -LiteralPath $stage -Recurse -Force }
        Remove-Item -LiteralPath $work -Recurse -Force
    }
}

if ($MyInvocation.InvocationName -ne '.') { Install-Dlss }
