#requires -Version 7.4
# Run from the VS 2022 x64 Native Tools prompt after reviewing both SDK licences.
# pwsh -NoProfile -File tools\dlss\ci-windows.ps1 [-NrArchive C:\...\nr.7z] [-OutputDll C:\...\fte-ngx-sr.dll]
# Build and ABI smoke test only. The optional local copy is not a release package.
param([string] $NrArchive, [string] $OutputDll)

$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true
$ProgressPreference = 'SilentlyContinue'

function Get-PinnedFile($Url, $Path, $Sha256, $LocalCopy) {
    if ($LocalCopy) {
        [IO.File]::Copy($LocalCopy, $Path)
    } else {
        Invoke-WebRequest -Uri $Url -OutFile $Path -MaximumRetryCount 2 -RetryIntervalSec 3
    }
    if ((Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash -ne $Sha256) {
        throw "SHA256 mismatch for $Url"
    }
}

if (!$IsWindows -or $env:VisualStudioVersion -ne '17.0' -or $env:VSCMD_ARG_TGT_ARCH -ne 'x64') {
    throw 'Run from the VS 2022 x64 Native Tools prompt.'
}
if ($OutputDll -and ($env:GITHUB_ACTIONS -or ![IO.Path]::IsPathFullyQualified($OutputDll) -or
        [IO.Path]::GetExtension($OutputDll) -ne '.dll' -or (Test-Path -LiteralPath $OutputDll))) {
    throw '-OutputDll is local only and requires a fresh absolute .dll path.'
}
if ($NrArchive -and (![IO.Path]::IsPathFullyQualified($NrArchive) -or !(Test-Path -LiteralPath $NrArchive -PathType Leaf))) {
    throw '-NrArchive requires an absolute path to the original NVIDIA archive.'
}
$sevenZip = "$env:ProgramFiles\7-Zip\7z.exe"
if (!(Test-Path -LiteralPath $sevenZip)) { $sevenZip = (Get-Command 7z.exe).Source }

$work = [IO.Directory]::CreateTempSubdirectory('fte-dlss-').FullName
Push-Location -LiteralPath $work
try {
    $nr = "$work\nr"
    $sr = "$work\sr"
    $version = 'vulkan-sdk-1.3.275.0'
    $vk = "$work\Vulkan-Headers-$version\include"
    $dll = "$work\fte-ngx-sr.dll"

    # Extract only the NR-specific Vulkan headers. Use the base SDK for shared headers.
    Get-PinnedFile 'https://d1oqksizpb0e3d.cloudfront.net/rtx-remix-ngx_sdk_dlnr@2.7z' "$work\nr.7z" `
        '4bb8651b3ac2180f23df1f39422c489810a13d445a94dc836c876c18c93ecefe' $NrArchive
    & $sevenZip x "$work\nr.7z" "-o$nr" 'include\nvsdk_ngx_defs_dlssnr.h' 'include\nvsdk_ngx_helpers_dlssnr_vk.h'

    Get-PinnedFile "https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/$version.tar.gz" "$work\vk.tar.gz" `
        'fcd2136a9feb0402820b334d8242773462cc47ed397aa20c8f4d04f7ea18d810'
    tar.exe -xzf "$work\vk.tar.gz" "Vulkan-Headers-$version/include"

    $base = 'https://raw.githubusercontent.com/NVIDIA/DLSS/v310.9.16'
    $files = @{
        'include/nvsdk_ngx.h' = 'dc38e7467cf415379c9d12ae1b6e4a494c453ed92720fb53e92aecb523e7b848'
        'include/nvsdk_ngx_defs.h' = 'ea23f33497cd274860d1c25a97644fce807dcb0037c594547203343103fad03e'
        'include/nvsdk_ngx_defs_vk.h' = '0a24d0861ace7d6b9362a67b7f08bea1b33ea123c5ce730b19133de8a891d031'
        'include/nvsdk_ngx_helpers.h' = '5bcbadfe7478b802cf6d3aca4dc5ddd7d0889b99726e69c63f9e9bd555f44471'
        'include/nvsdk_ngx_helpers_cuda.h' = 'f2851a76107bdf4fbcb7b261f3c35573c312d8ecb4bc18fb02d9e2cec7705042'
        'include/nvsdk_ngx_helpers_d3d.h' = 'ec75224f36ed6580baaf250fa83620405ad81a1d98c2c436654a0c9cf6a6b8ba'
        'include/nvsdk_ngx_helpers_vk.h' = 'c192bff72138f12f770db48e12c1d8f712dfc81ea0e8e055ebb27d8dd1b31623'
        'include/nvsdk_ngx_params.h' = '943bc8cc5cdae03b6303016fbad3183636f2335ae27a2d18776798c3b4efabbc'
        'include/nvsdk_ngx_vk.h' = '2d364ce7132881eb669e9498fd570d74cba563b1fbebc82c235f8e1ad2dd8b6d'
        'lib/Windows_x86_64/x64/nvsdk_ngx_s.lib' = '7b9a5239c1145af5f645ab472aa066f9ea79db36ac819562312aae69d65f3765'
    }
    foreach ($file in $files.Keys) {
        $path = Join-Path $sr $file
        [void][IO.Directory]::CreateDirectory((Split-Path -Parent $path))
        Get-PinnedFile "$base/$file" $path $files[$file]
    }

    & "$PSScriptRoot\build-sr-windows.cmd" $sr $vk $dll $nr
    cl.exe /nologo /TC /std:c11 /MT "/I$vk" "$PSScriptRoot\ci-windows.c"
    & "$work\ci-windows.exe" $dll
    if ($OutputDll) { [IO.File]::Copy($dll, $OutputDll) }
} finally {
    Pop-Location
    Remove-Item -LiteralPath $work -Recurse -Force
}
