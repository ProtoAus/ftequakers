#requires -Version 7.4
# Offline contract tests. No game, SDK, network, external processes or DLLs required.
$ErrorActionPreference = 'Stop'
$root = [IO.Directory]::CreateTempSubdirectory('wos-dlss-check-').FullName
try {
    . "$PSScriptRoot/setup-windows.ps1" -GameDir $root
    function Check($Ok, $Reason) { if (!$Ok) { throw $Reason } }
    function Reject([scriptblock] $Action, $Pattern) {
        try { & $Action } catch { if (($_ | Out-String) -match $Pattern) { return }; throw }
        throw "Expected rejection: $Pattern"
    }
    function Invoke-WebRequest { throw 'Unexpected network request' }
    # No real trust-store calls in this test. A valid signature alone must not be
    # enough if it is for a publisher other than NVIDIA.
    $trust = @{ Status = 'NotSigned'; Name = 'NVIDIA Corporation' }
    function Get-AuthenticodeSignature {
        $cert = [pscustomobject]@{ Publisher = $trust.Name }
        $cert | Add-Member ScriptMethod GetNameInfo { return $this.Publisher }
        [pscustomobject]@{ Status = $trust.Status; SignerCertificate = $cert }
    }
    Reject { Assert-Nvidia 'test' } 'signature check failed'
    $trust.Status = 'Valid'
    $trust.Name = 'Other publisher'
    Reject { Assert-Nvidia 'test' } 'signature check failed'
    $trust.Name = 'NVIDIA Corporation'
    Assert-Nvidia 'test'
    $dest = Join-Path $root 'game [local]/dlss'
    $stage = Join-Path $root 'stage'
    [void][IO.Directory]::CreateDirectory((Split-Path $dest))
    [void][IO.Directory]::CreateDirectory($stage)
    [IO.File]::WriteAllText("$stage/existing", 'keep')
    $hash = (Get-FileHash -LiteralPath "$stage/existing").Hash
    Get-SetupFile '' "$root/local-copy" $hash "$stage/existing"
    Reject { Get-SetupFile '' "$root/rejected" ('0' * 64) "$stage/existing" } 'SHA256 mismatch'
    Check (![IO.Directory]::Exists($dest)) 'Bad download created a destination'
    Publish-DlssFiles $stage $dest @('existing')
    Check (![IO.Directory]::Exists($stage)) 'First install did not rename the staged folder'
    [void][IO.Directory]::CreateDirectory($stage)
    [IO.File]::WriteAllText("$stage/another", 'added')
    [IO.File]::WriteAllText("$stage/existing", 'conflict')
    Reject { Publish-DlssFiles $stage $dest @('another','existing') } 'SHA256 mismatch'
    Assert-Hash "$dest/existing" $hash
    Check (![IO.File]::Exists("$dest/another")) 'A failed merge left a partial file'
    [IO.File]::WriteAllText("$stage/existing", 'keep')
    [IO.File]::WriteAllText("$stage/another", 'added')
    Publish-DlssFiles $stage $dest @('another','existing')
    Assert-Hash "$dest/existing" $hash
    Check ([IO.File]::ReadAllText("$dest/another") -eq 'added') 'Missing merged file'
    if (!$IsWindows) {
        [void][IO.Directory]::CreateSymbolicLink("$root/linked", $dest)
        Reject { Assert-PlainPath "$root/linked/other" } 'links or junctions'
        [void][IO.File]::CreateSymbolicLink("$root/dangling", "$root/missing")
        Reject { Assert-PlainPath "$root/dangling" } 'links or junctions'
    }
    Write-Host 'DLSS setup: signature policy, hash checks, fresh install, safe merge, collision rollback and path checks passed.'
} finally {
    Remove-Item -LiteralPath $root -Recurse -Force
}
